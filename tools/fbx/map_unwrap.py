# Blender (background): Smart UV unwrap of map meshes, each into its own 0-1 square.
#   blender -b --factory-startup --python map_unwrap.py -- WORK LIST OUT
# LIST: text file of job numbers. Writes OUT/<job>.uv: float32 [triangles, 3, 2] in the geo/<job>.bin
# triangle order (groups concatenated), and prints one "unwrapped" line per mesh.
import bpy, math, pathlib, struct, sys, time
import numpy as np
argv = sys.argv[sys.argv.index('--') + 1:]
work, out = pathlib.Path(argv[0]), pathlib.Path(argv[2])
jobs = [int(x) for x in pathlib.Path(argv[1]).read_text().split()]
MARGIN = 0.004
out.mkdir(parents=True, exist_ok=True)
bpy.ops.wm.read_factory_settings(use_empty=True)


def load(job):
    b = (work / 'geo' / f'{job}.bin').read_bytes()
    V, fl = struct.unpack_from('<II', b, 0)
    o = 8
    pos = np.frombuffer(b, '<f4', V * 3, o).reshape(-1, 3); o += V * 12
    if fl & 1: o += V * 12
    if fl & 2: o += V * 8
    faces = []
    while o < len(b):
        t, p = struct.unpack_from('<II', b, o); o += 8
        faces.append(np.frombuffer(b, '<u4', t * 3, o).reshape(-1, 3)); o += t * 12 + p * 5
    return pos, np.concatenate(faces)


t0 = time.time()
for job in jobs:
    if (out / f'{job}.uv').exists():
        continue
    pos, faces = load(job)
    # Only the referenced vertices; triangles keep their order (polygon i = triangle i).
    used, inv = np.unique(faces, return_inverse=True)
    f = inv.reshape(-1, 3).astype(np.int32)
    me = bpy.data.meshes.new(str(job))
    me.vertices.add(len(used))
    me.vertices.foreach_set('co', pos[used].ravel())
    me.loops.add(f.size)
    me.loops.foreach_set('vertex_index', f.ravel())
    me.polygons.add(len(f))
    me.polygons.foreach_set('loop_start', np.arange(0, f.size, 3, dtype=np.int32))
    me.update(calc_edges=True)
    assert len(me.polygons) == len(f), (job, len(me.polygons), len(f))
    me.uv_layers.new(name='BakedUV')
    ob = bpy.data.objects.new(str(job), me)
    bpy.context.scene.collection.objects.link(ob)
    bpy.context.view_layer.objects.active = ob
    ob.select_set(True)
    bpy.ops.object.mode_set(mode='EDIT')
    bpy.ops.mesh.select_all(action='SELECT')
    bpy.ops.uv.smart_project(angle_limit=math.radians(66), island_margin=MARGIN, area_weight=1.0, correct_aspect=True,
                             scale_to_bounds=False)
    bpy.ops.uv.pack_islands(rotate=True, margin=MARGIN, shape_method='CONCAVE')
    bpy.ops.object.mode_set(mode='OBJECT')
    uv = np.empty(f.size * 2, np.float32)
    me.uv_layers['BakedUV'].data.foreach_get('uv', uv)
    (out / f'{job}.uv.tmp').write_bytes(uv.tobytes())
    (out / f'{job}.uv.tmp').replace(out / f'{job}.uv')
    print('unwrapped', job, len(f), f'{time.time() - t0:.1f}s', flush=True)
    bpy.data.objects.remove(ob)
    bpy.data.meshes.remove(me)
print('done', len(jobs), f'{time.time() - t0:.1f}s')
