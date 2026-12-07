# Blender (background): build the map FBX from map_export.py's work folder.
#   blender -b --factory-startup --python map_fbx.py -- WORK OUT NAME PAGE_SIZE [MERGE_TRIS [CELL]]
# A model of more than MERGE_TRIS triangles (default 1000) is one mesh shared by an object per
# placement (BakedUV: its square in the atlas page; GameUV: the game's own texcoord 0 when decoded;
# custom normals from the vertex stream). The placements of the smaller models are baked into world
# space and merged into one object per CELL-metre cube (default 32) of their positions: in the hangar
# that is 64,180 of 78,525 placements, and tens of thousands of objects were what made the scene slow
# to load, select and draw. One material per page from map_export.py's textures (metallic and
# emission only where the page has any). fbx_objects.json in WORK says what went where (map_verify.py).
import bpy, json, math, pathlib, struct, sys, time
import numpy as np
from mathutils import Matrix
argv = sys.argv[sys.argv.index('--') + 1:]
work, out, name, P = pathlib.Path(argv[0]), pathlib.Path(argv[1]), argv[2], int(argv[3])
MERGE_TRIS = int(argv[4]) if len(argv) > 4 else 1000
CELL = float(argv[5]) if len(argv) > 5 else 32.0
t0 = time.time()
exported = json.loads((work / 'meshes.json').read_text())  # map_export.py's selection
layout = json.loads((work / 'layout.json').read_text())
place = {int(j): v for j, v in layout['place'].items()}
bpy.ops.wm.read_factory_settings(use_empty=True)
scene = bpy.context.scene
scene.unit_settings.system = 'METRIC'


def geometry(m):
    b = (work / 'geo' / f'{m["job"]}.bin').read_bytes()
    V, fl = struct.unpack_from('<II', b, 0)
    o = 8
    pos = np.frombuffer(b, '<f4', V * 3, o).reshape(-1, 3); o += V * 12
    nrm = uv = None
    if fl & 1: nrm = np.frombuffer(b, '<f4', V * 3, o).reshape(-1, 3); o += V * 12
    if fl & 2: uv = np.frombuffer(b, '<f4', V * 2, o).reshape(-1, 2); o += V * 8
    faces = []
    while o < len(b):
        t, p = struct.unpack_from('<II', b, o); o += 8
        faces.append(np.frombuffer(b, '<u4', t * 3, o).reshape(-1, 3)); o += t * 12 + p * 5
    return pos, nrm, uv, np.concatenate(faces)


def model(m):
    """The mesh in object space: vertices, faces, per-loop atlas and game UVs, unit vertex normals."""
    pos, nrm, guv, f = geometry(m)
    used, inv = np.unique(f, return_inverse=True)
    f = inv.reshape(-1, 3).astype(np.int32)
    page, x, y, s = place[m['job']]
    u = np.clip(np.fromfile(work / 'uv' / f'{m["job"]}.uv', '<f4').reshape(-1, 3, 2), 0, 1)
    atlas = np.stack([(x + 1 + u[..., 0] * (s - 2)) / P, (y + 1 + u[..., 1] * (s - 2)) / P], -1).astype(np.float32)
    g = None
    if guv is not None:
        g = guv[used][f].astype(np.float32).copy()
        g[..., 1] = 1 - g[..., 1]  # D3D texcoords: v down
    n = None
    if nrm is not None:
        n = nrm[used].astype(np.float64)
        n /= np.maximum(np.linalg.norm(n, axis=1, keepdims=True), 1e-12)
    return dict(pos=pos[used].astype(np.float64), f=f, atlas=atlas, game=g, n=n, page=page)


def texture(nodes, file, x, y, colour=True):
    n = nodes.new('ShaderNodeTexImage')
    n.image = bpy.data.images.load(str(out / 'textures' / file), check_existing=True)
    n.image.colorspace_settings.name = 'sRGB' if colour else 'Non-Color'
    n.location = (x, y)
    return n


materials = {}
def material(page):
    if page in materials:
        return materials[page]
    mat = bpy.data.materials.new(f'page{page:03d}')
    mat.use_nodes = True
    nt = mat.node_tree
    bsdf = nt.nodes['Principled BSDF']
    p = f'page{page:03d}_'
    base = texture(nt.nodes, p + 'base_color.png', -600, 300)
    nt.links.new(base.outputs['Color'], bsdf.inputs['Base Color'])
    rough = texture(nt.nodes, p + 'roughness.png', -600, 0, False)
    nt.links.new(rough.outputs['Color'], bsdf.inputs['Roughness'])
    if (out / 'textures' / (p + 'metallic.png')).exists():
        metal = texture(nt.nodes, p + 'metallic.png', -600, -250, False)
        nt.links.new(metal.outputs['Color'], bsdf.inputs['Metallic'])
    else:
        bsdf.inputs['Metallic'].default_value = 0.0
    if (out / 'textures' / (p + 'emission_color.png')).exists():
        emit = texture(nt.nodes, p + 'emission_color.png', -600, -500)
        nt.links.new(emit.outputs['Color'], bsdf.inputs['Emission Color'])
        bsdf.inputs['Emission Strength'].default_value = 1.0
    else:
        bsdf.inputs['Emission Strength'].default_value = 0.0
    materials[page] = mat
    return mat


def build(label, pos, f, atlas, game, n, pages, slots):
    """A Blender mesh from flat arrays: pages[i] is face i's material slot index into slots."""
    me = bpy.data.meshes.new(label)
    me.vertices.add(len(pos))
    me.vertices.foreach_set('co', pos.astype(np.float32).ravel())
    me.loops.add(f.size)
    me.loops.foreach_set('vertex_index', f.ravel())
    me.polygons.add(len(f))
    me.polygons.foreach_set('loop_start', np.arange(0, f.size, 3, dtype=np.int32))
    me.update(calc_edges=True)
    me.uv_layers.new(name='BakedUV').data.foreach_set('uv', atlas.ravel())
    if game is not None:
        me.uv_layers.new(name='GameUV').data.foreach_set('uv', game.ravel())
    for page in slots:
        me.materials.append(material(page))
    if len(slots) > 1:
        me.polygons.foreach_set('material_index', pages.astype(np.int32))
    if n is not None:
        me.polygons.foreach_set('use_smooth', np.ones(len(f), bool))
        me.normals_split_custom_set_from_vertices(n.astype(np.float32).tolist())  # zero = Blender's own
    me.validate(clean_customdata=False)
    return me


# Object names are TAG.ROW; a tag that stands for several meshes (an entity model's parts, as in the exp
# activity maps) adds the job, so names stay unique and map_verify.py can match them.
tags = {}
for m in exported:
    tags[m['tag']] = tags.get(m['tag'], 0) + 1
root = bpy.data.collections.new(name)
scene.collection.children.link(root)
cells = {}
record = {'merge_tris': MERGE_TRIS, 'cell': CELL, 'instanced': {}, 'cells': {}}
objects = faces = 0
for m in exported:
    tris = sum(g['tris'] for g in m['groups'])
    if tris <= MERGE_TRIS:
        for i, r in enumerate(m['rows']):
            key = tuple(int(math.floor(r[k] / CELL)) for k in (3, 7, 11))
            cells.setdefault(key, []).append((m, i))
        continue
    g = model(m)
    me = build(f'{m["kind"]}_{m["tag"]}_{m["job"]}', g['pos'], g['f'], g['atlas'], g['game'], g['n'], None, [g['page']])
    faces += len(me.polygons)
    stem = m['tag'] if tags[m['tag']] == 1 else f'{m["tag"]}-{m["job"]}'
    for i, r in enumerate(m['rows']):
        ob = bpy.data.objects.new(f'{stem}.{i}', me)
        ob.matrix_world = Matrix((r[0:4], r[4:8], r[8:12], (0, 0, 0, 1)))
        root.objects.link(ob)
        record['instanced'][ob.name] = [r[3], r[7], r[11]]
        objects += 1
print('instanced objects', objects, 'faces', faces, f'{time.time() - t0:.0f}s', flush=True)

cache = {}
merged_faces = 0
for key, members in sorted(cells.items()):
    parts = {k: [] for k in ('pos', 'f', 'atlas', 'game', 'n', 'page')}
    base = 0
    lo, hi = np.full(3, np.inf), np.full(3, -np.inf)
    for m, i in members:
        if m['job'] not in cache:
            cache[m['job']] = model(m)
        g = cache[m['job']]
        M = np.array(m['rows'][i], np.float64).reshape(3, 4)
        R, t = M[:, :3], M[:, 3]
        w = g['pos'] @ R.T + t
        f, atlas, game = g['f'], g['atlas'], g['game']
        if np.linalg.det(R) < 0:  # a mirrored placement: keep the faces turned outwards
            f, atlas = f[:, ::-1], atlas[:, ::-1]
            game = None if game is None else game[:, ::-1]
        parts['pos'].append(w)
        parts['f'].append(f + base)
        parts['atlas'].append(atlas)
        parts['game'].append(game if game is not None else np.zeros_like(atlas))
        if g['n'] is not None:
            nn = g['n'] @ np.linalg.inv(R)
            parts['n'].append(nn / np.maximum(np.linalg.norm(nn, axis=1, keepdims=True), 1e-12))
        else:
            parts['n'].append(np.zeros_like(w))
        parts['page'].append(np.full(len(f), g['page'], np.int32))
        base += len(w)
        lo, hi = np.minimum(lo, w.min(0)), np.maximum(hi, w.max(0))
    pages = np.concatenate(parts['page'])
    slots, index = np.unique(pages, return_inverse=True)
    label = 'cell_' + '_'.join(str(k) for k in key)
    me = build(label, np.concatenate(parts['pos']), np.concatenate(parts['f']), np.concatenate(parts['atlas']),
               np.concatenate(parts['game']), np.concatenate(parts['n']), index, [int(s) for s in slots])
    ob = bpy.data.objects.new(label, me)
    root.objects.link(ob)
    record['cells'][label] = {'placements': len(members), 'faces': len(me.polygons), 'min': lo.tolist(), 'max': hi.tolist()}
    merged_faces += len(me.polygons)
    objects += 1
print('cells', len(cells), 'merged placements', sum(len(v) for v in cells.values()), 'faces', merged_faces,
      'objects', objects, f'{time.time() - t0:.0f}s', flush=True)
(work / 'fbx_objects.json').write_text(json.dumps(record))
bpy.ops.export_scene.fbx(filepath=str(out / f'{name}.fbx'), use_selection=False, object_types={'MESH'},
                         mesh_smooth_type='OFF', use_mesh_modifiers=False, path_mode='RELATIVE', embed_textures=False,
                         use_custom_props=False, add_leaf_bones=False, bake_anim=False)
print('wrote', out / f'{name}.fbx', f'{(out / f"{name}.fbx").stat().st_size / 2**20:.0f} MiB', f'{time.time() - t0:.0f}s')
