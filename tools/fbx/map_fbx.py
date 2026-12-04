# Blender (background): build the map FBX from map_export.py's work folder.
#   blender -b --factory-startup --python map_fbx.py -- WORK OUT NAME PAGE_SIZE
# One mesh per unique model (BakedUV: its square in the atlas page; GameUV: the game's own texcoord 0
# when decoded; custom normals from the vertex stream), one object per placement sharing it, one
# material per page from finalize.py's textures.
import bpy, json, math, pathlib, struct, sys, time
import numpy as np
from mathutils import Matrix
argv = sys.argv[sys.argv.index('--') + 1:]
work, out, name, P = pathlib.Path(argv[0]), pathlib.Path(argv[1]), argv[2], int(argv[3])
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
    metal = texture(nt.nodes, p + 'metallic.png', -600, -250, False)
    nt.links.new(metal.outputs['Color'], bsdf.inputs['Metallic'])
    emit = texture(nt.nodes, p + 'emission_color.png', -600, -500)
    nt.links.new(emit.outputs['Color'], bsdf.inputs['Emission Color'])
    bsdf.inputs['Emission Strength'].default_value = 1.0
    materials[page] = mat
    return mat


meshes = {}
total_faces = 0
flipped = 0
for m in exported:
    pos, nrm, guv, f = geometry(m)
    used, inv = np.unique(f, return_inverse=True)
    f = inv.reshape(-1, 3).astype(np.int32)
    me = bpy.data.meshes.new(f'{m["kind"]}_{m["tag"]}_{m["job"]}')
    me.vertices.add(len(used))
    me.vertices.foreach_set('co', pos[used].ravel())
    me.loops.add(f.size)
    me.loops.foreach_set('vertex_index', f.ravel())
    me.polygons.add(len(f))
    me.polygons.foreach_set('loop_start', np.arange(0, f.size, 3, dtype=np.int32))
    me.update(calc_edges=True)
    assert len(me.polygons) == len(f)
    page, x, y, s = place[m['job']]
    u = np.clip(np.fromfile(work / 'uv' / f'{m["job"]}.uv', '<f4').reshape(-1, 3, 2), 0, 1)
    atlas = np.stack([(x + 1 + u[..., 0] * (s - 2)) / P, (y + 1 + u[..., 1] * (s - 2)) / P], -1).astype(np.float32)
    me.uv_layers.new(name='BakedUV').data.foreach_set('uv', atlas.ravel())
    if guv is not None:
        g = guv[used][f].astype(np.float32).copy()
        g[..., 1] = 1 - g[..., 1]  # D3D texcoords: v down
        me.uv_layers.new(name='GameUV').data.foreach_set('uv', g.ravel())
    me.materials.append(material(page))
    if nrm is not None:
        n = nrm[used].astype(np.float64)
        n /= np.maximum(np.linalg.norm(n, axis=1, keepdims=True), 1e-12)
        p = pos[used][f]
        face_n = np.cross(p[:, 1] - p[:, 0], p[:, 2] - p[:, 0])
        flipped += int((np.einsum('ij,ij->i', face_n, n[f].mean(1)) < 0).sum())
        me.polygons.foreach_set('use_smooth', np.ones(len(f), bool))
        me.normals_split_custom_set_from_vertices(n.astype(np.float32).tolist())
    me.validate(clean_customdata=False)
    meshes[m['job']] = me
    total_faces += len(me.polygons)
print('meshes', len(meshes), 'faces', total_faces, 'faces facing against their vertex normals', flipped,
      f'{time.time() - t0:.0f}s', flush=True)

root = bpy.data.collections.new(name)
scene.collection.children.link(root)
# Object names are TAG.ROW; a tag that stands for several meshes (an entity model's parts, as in the exp
# activity maps) adds the job, so names stay unique and map_verify.py can match them.
tags = {}
for m in exported:
    tags[m['tag']] = tags.get(m['tag'], 0) + 1
objects = 0
for m in exported:
    me = meshes[m['job']]
    stem = m['tag'] if tags[m['tag']] == 1 else f'{m["tag"]}-{m["job"]}'
    for i, r in enumerate(m['rows']):
        ob = bpy.data.objects.new(f'{stem}.{i}', me)
        ob.matrix_world = Matrix((r[0:4], r[4:8], r[8:12], (0, 0, 0, 1)))
        root.objects.link(ob)
        objects += 1
print('objects', objects, f'{time.time() - t0:.0f}s', flush=True)
bpy.ops.export_scene.fbx(filepath=str(out / f'{name}.fbx'), use_selection=False, object_types={'MESH'},
                         mesh_smooth_type='OFF', use_mesh_modifiers=False, path_mode='RELATIVE', embed_textures=False,
                         use_custom_props=False, add_leaf_bones=False, bake_anim=False)
print('wrote', out / f'{name}.fbx', f'{(out / f"{name}.fbx").stat().st_size / 2**20:.0f} MiB', f'{time.time() - t0:.0f}s')
