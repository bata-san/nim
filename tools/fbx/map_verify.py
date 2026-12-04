# Blender (background): read the map FBX back and compare it with map_export.py's work folder.
#   blender -b --factory-startup --python map_verify.py -- WORK FBX
import bpy, json, pathlib, sys, time
import numpy as np
argv = sys.argv[sys.argv.index('--') + 1:]
work, fbx = pathlib.Path(argv[0]), pathlib.Path(argv[1])
t0 = time.time()
exported = json.loads((work / 'meshes.json').read_text())  # map_export.py's selection
layout = json.loads((work / 'layout.json').read_text())
bpy.ops.wm.read_factory_settings(use_empty=True)
bpy.ops.import_scene.fbx(filepath=str(fbx))
obs = [o for o in bpy.data.objects if o.type == 'MESH']
data = {o.data for o in obs}
faces = sum(len(me.polygons) for me in data)
want_objects = sum(len(m['rows']) for m in exported)
want_faces = sum(g['tris'] for m in exported for g in m['groups'])
print('objects', len(obs), 'of', want_objects)
print('meshes', len(data), 'of', len(exported))
print('faces', faces, 'of', want_faces, '(the importer merges faces with the same three vertices)')
print('materials', len({mat for me in data for mat in me.materials if mat}), 'of', layout['pages'])
# Placement error: every object's world translation against its manifest row (FBX axes converted back).
tags = {}
for m in exported:
    tags[m['tag']] = tags.get(m['tag'], 0) + 1
rows = {}
for m in exported:
    stem = m['tag'] if tags[m['tag']] == 1 else f'{m["tag"]}-{m["job"]}'  # as map_fbx.py names them
    for i, r in enumerate(m['rows']):
        rows[f'{stem}.{i}'] = np.array([r[3], r[7], r[11]])
err = [np.linalg.norm(np.array(o.matrix_world.translation) - rows[o.name]) for o in obs if o.name in rows]
print('placements matched by name', len(err), 'max translation error m', max(err) if err else None)
uv = all('BakedUV' in me.uv_layers for me in data)
print('BakedUV on every mesh', uv, f'{time.time() - t0:.0f}s')
