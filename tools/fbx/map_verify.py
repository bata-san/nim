# Blender (background): read the map FBX back and compare it with map_export.py's work folder.
#   blender -b --factory-startup --python map_verify.py -- WORK FBX
# Instanced placements are matched by name and translation; merged cells (map_fbx.py) by face count
# and world bounds.
import bpy, json, pathlib, sys, time
import numpy as np
argv = sys.argv[sys.argv.index('--') + 1:]
work, fbx = pathlib.Path(argv[0]), pathlib.Path(argv[1])
t0 = time.time()
exported = json.loads((work / 'meshes.json').read_text())  # map_export.py's selection
layout = json.loads((work / 'layout.json').read_text())
record = json.loads((work / 'fbx_objects.json').read_text())  # map_fbx.py: what went where
bpy.ops.wm.read_factory_settings(use_empty=True)
bpy.ops.import_scene.fbx(filepath=str(fbx))
obs = {o.name: o for o in bpy.data.objects if o.type == 'MESH'}
want_objects = len(record['instanced']) + len(record['cells'])
placements = sum(len(m['rows']) for m in exported)
merged = sum(c['placements'] for c in record['cells'].values())
print('objects', len(obs), 'of', want_objects, f'({len(record["instanced"])} instanced, {len(record["cells"])} cells of '
      f'{merged} merged placements; {placements} placements in all)')
print('placements accounted for', len(record['instanced']) + merged, 'of', placements)
data = {o.data for o in obs.values()}
print('meshes', len(data), 'faces', sum(len(me.polygons) for me in data))
pages = {mat.name for me in data for mat in me.materials if mat}
print('materials', len(pages), 'of', layout['pages'])
err = [np.linalg.norm(np.array(obs[n].matrix_world.translation) - np.array(t)) for n, t in record['instanced'].items() if n in obs]
print('instanced placements matched by name', len(err), 'max translation error m', max(err) if err else None)
bad_faces = bad_bounds = 0
worst = 0.0
for n, c in record['cells'].items():
    o = obs.get(n)
    if o is None:
        continue
    bad_faces += len(o.data.polygons) != c['faces']
    co = np.empty(len(o.data.vertices) * 3, np.float32)
    o.data.vertices.foreach_get('co', co)
    co = co.reshape(-1, 3) @ np.array(o.matrix_world)[:3, :3].T + np.array(o.matrix_world.translation)
    d = max(np.abs(co.min(0) - c['min']).max(), np.abs(co.max(0) - c['max']).max())
    worst = max(worst, d)
    bad_bounds += d > 1e-3
print('cells with other face counts', bad_faces, 'with other bounds', bad_bounds, 'max bounds error m', worst)
uv = all('BakedUV' in me.uv_layers for me in data)
print('BakedUV on every mesh', uv, f'{time.time() - t0:.0f}s')
