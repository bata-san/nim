# Export a whole map (every static mesh and placed entity model, every placement) as one FBX whose
# opaque materials are baked from the game's own shaders into packed texture atlases (PROGRESS 3.143).
#
#   python tools/fbx/map_export.py BUBBLE [--out DIR] [--name NAME] [--pages 32] [--page-size 4096]
#          [--activity TAG [--activity-map N]] [--center x,y,z --radius R] [--max-density 256]
#
# --activity loads the activity's node tables as the GUI's mode selection does (the map as that
# activity places it). --center/--radius keep the placements whose world bounds reach the sphere.
#
# Run from the repository root after `cmake --build build --config Release`. Needs Blender 4.5 and the
# Windows SDK dxc.exe. Works in out/fbx-work/map-NAME/ and writes DIR/NAME/ (game data: never commit).
# Every step keeps its results, so a rerun continues where the last one stopped.
#
#  1. nimshade (NIM_MAP_EXPORT_DUMP) writes each mesh's object-space geometry, its SV_PrimitiveID ->
#     triangle table and VS output signature per opaque LOD-0 group, and every placement.
#  2. Blender Smart UV unwraps each mesh into its own 0-1 square (parallel processes).
#  3. Each mesh gets a power-of-two square sized by its surface area (one texel density for the
#     map, capped at --max-mesh texels); the squares are packed without gaps into --page-size pages.
#  4. One geometry shader per group and chunk of 5,461 primitives moves every triangle to its place
#     in the page (gen_gs.py's method; the table is packed as 16-bit coordinates).
#  5. nimshade (NIM_MAP_BAKE_DIR) draws each page's meshes at one placement (nearest --center) with the
#     original VS and PS; the G-buffer it writes is the page's texture set (finalize.py).
#  6. Blender writes the FBX (one mesh per unique model, one object per placement sharing it) and
#     reads it back to verify.
import argparse, concurrent.futures as cf, json, math, os, pathlib, shutil, struct, subprocess, sys, time
import numpy as np

ROOT = pathlib.Path(__file__).resolve().parents[2]
TOOLS = pathlib.Path(__file__).resolve().parent
NIMSHADE = ROOT / 'build/Release/nimshade.exe'
BLENDER = pathlib.Path(os.environ.get('BLENDER', r'C:/Program Files/Blender Foundation/Blender 4.5/blender.exe'))
DXC = pathlib.Path(os.environ.get('DXC', r'C:/Program Files (x86)/Windows Kits/10/bin/10.0.26100.0/x64/dxc.exe'))
CHUNK = 5461  # primitives per GS: 3 uints each in a uint4[4096] table (larger tables read back wrong)
MAP_FLAGS = ['--map-radius', '0', '--no-sky-objects', '--no-fx', '--no-lights', '--no-map-decals', '--no-atmosphere',
             '--no-cubemaps', '--no-shadows']

ap = argparse.ArgumentParser()
ap.add_argument('bubble')
ap.add_argument('--out', default=str(ROOT / 'out/fbx'))
ap.add_argument('--name')
ap.add_argument('--pages', type=int, default=32)
ap.add_argument('--page-size', type=int, default=4096)
ap.add_argument('--min-mesh', type=int, default=16)
ap.add_argument('--max-mesh', type=int, default=2048)
ap.add_argument('--workers', type=int, default=os.cpu_count())
ap.add_argument('--unwrappers', type=int, default=8)
ap.add_argument('--no-verify', action='store_true')
ap.add_argument('--activity')
ap.add_argument('--activity-map', type=int, default=0)
ap.add_argument('--center')
ap.add_argument('--radius', type=float, default=0)
ap.add_argument('--max-density', type=float, default=1e9, help='texels per metre at most')
ap.add_argument('--merge-tris', type=int, default=1000,
                help='models of at most this many triangles are merged per cell instead of instanced (0: none)')
ap.add_argument('--cell', type=float, default=32, help='merge cell size in metres')
args = ap.parse_args()
bubble = args.bubble.upper()
name = args.name or f'map_{bubble}'
work = ROOT / 'out/fbx-work' / f'map-{name}'
out = pathlib.Path(args.out) / name
work.mkdir(parents=True, exist_ok=True)
P = args.page_size
os.environ['NIM_HEADLESS'] = '1'
if args.activity:
    MAP_FLAGS += ['--activity', args.activity.upper(), '--activity-map', str(args.activity_map)]


def run(cmd, env=None, log=None, cwd=None):
    r = subprocess.run([str(c) for c in cmd], cwd=cwd or work, env={**os.environ, **(env or {})},
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors='replace')
    if log:
        (work / log).write_text(r.stdout)
    if r.returncode:
        sys.exit(f'failed ({r.returncode}): {" ".join(map(str, cmd))}\n{r.stdout[-3000:]}')
    return r.stdout


def step(text):
    print(time.strftime('%H:%M:%S'), text, flush=True)


# ---- 1. geometry -------------------------------------------------------------------------------
if not (work / 'manifest.json').exists():
    step('dump geometry')
    run([NIMSHADE, bubble, work / 'probe', '--size', '256x256', *MAP_FLAGS], env={'NIM_MAP_EXPORT_DUMP': str(work), 'NIM_MAP_EXPORT_SHADERS': '1'}, log='dump.log')
manifest = json.loads((work / 'manifest.json').read_text())
step(f'map: {len(manifest["meshes"])} meshes, {sum(len(m["rows"]) for m in manifest["meshes"])} placements')


def geometry(m):
    b = (work / 'geo' / f'{m["job"]}.bin').read_bytes()
    V, fl = struct.unpack_from('<II', b, 0)
    o = 8
    pos = np.frombuffer(b, '<f4', V * 3, o).reshape(-1, 3); o += V * 12
    nrm = uv = None
    if fl & 1: nrm = np.frombuffer(b, '<f4', V * 3, o).reshape(-1, 3); o += V * 12
    if fl & 2: uv = np.frombuffer(b, '<f4', V * 2, o).reshape(-1, 2); o += V * 8
    groups = []
    for g in m['groups']:
        t, p = struct.unpack_from('<II', b, o); o += 8
        tris = np.frombuffer(b, '<u4', t * 3, o).reshape(-1, 3); o += t * 12
        prims = np.frombuffer(b, '<i4', p, o); o += p * 4
        odd = np.frombuffer(b, '<u1', p, o); o += p
        groups.append((tris, prims, odd))
    return pos, nrm, uv, groups


# ---- selection: the placements whose world bounds reach the sphere -----------------------------
# meshes.json: the exported meshes, each with its kept rows and bake_row (the index, among the dump's
# rows, of the placement the bake draws: the kept one nearest the centre).
selection_file = work / 'meshes.json'
if not selection_file.exists():
    centre = np.array([float(v) for v in args.center.split(',')]) if args.center else None
    selected = []
    for m in manifest['meshes']:
        rows = np.array(m['rows'], np.float64).reshape(-1, 3, 4)
        if centre is None or args.radius <= 0:
            keep = np.arange(len(rows))
        else:
            pos = geometry(m)[0]
            lo, hi = pos.min(0).astype(np.float64), pos.max(0).astype(np.float64)
            corners = np.array([[x, y, z] for x in (lo[0], hi[0]) for y in (lo[1], hi[1]) for z in (lo[2], hi[2])])
            world = np.einsum('rij,cj->rci', rows[:, :, :3], corners) + rows[:, None, :, 3]
            gap = np.maximum(0, np.maximum(world.min(1) - centre, centre - world.max(1)))
            keep = np.nonzero(np.linalg.norm(gap, axis=1) <= args.radius)[0]
        if not len(keep):
            continue
        ref = centre if centre is not None else rows[keep[0], :, 3]
        near = keep[np.argmin(np.linalg.norm(rows[keep, :, 3] - ref, axis=1))]
        selected.append({**m, 'rows': [m['rows'][i] for i in keep], 'bake_row': int(near), 'bake_at': rows[near, :, 3].tolist()})
    selection_file.write_text(json.dumps(selected))
meshes = json.loads(selection_file.read_text())
step(f'export: {len(meshes)} meshes, {sum(len(m["rows"]) for m in meshes)} placements, '
     f'{sum(g["tris"] for m in meshes for g in m["groups"])} triangles')


# ---- 2. unwrap ---------------------------------------------------------------------------------
uvdir = work / 'uv'
todo = [m for m in meshes if not (uvdir / f'{m["job"]}.uv').exists()]
if todo:
    step(f'unwrap {len(todo)} meshes in {args.unwrappers} Blender processes')
    todo.sort(key=lambda m: -sum(g['tris'] for g in m['groups']))
    procs = []
    for k in range(args.unwrappers):
        lst = work / f'unwrap{k}.txt'
        lst.write_text(' '.join(str(m['job']) for m in todo[k::args.unwrappers]))
        log = open(work / f'unwrap{k}.log', 'w')
        procs.append((subprocess.Popen([str(BLENDER), '-b', '--factory-startup', '--python', str(TOOLS / 'map_unwrap.py'), '--',
                                        str(work), str(lst), str(uvdir)], stdout=log, stderr=subprocess.STDOUT), log))
    for p, log in procs:
        p.wait(); log.close()
    missing = [m['job'] for m in meshes if not (uvdir / f'{m["job"]}.uv').exists()]
    if missing:
        sys.exit(f'unwrap failed for {len(missing)} meshes (see unwrap*.log), e.g. {missing[:5]}')


# ---- 3. texel allocation and packing ----------------------------------------------------------
layout_file = work / 'layout.json'
if not layout_file.exists():
    step('allocate atlas squares')
    need = {}  # job -> texels per unit density (sqrt(world area / used uv area))
    for m in meshes:
        pos, _, _, groups = geometry(m)
        f = np.concatenate([g[0] for g in groups])
        a = pos[f]
        area = 0.5 * np.linalg.norm(np.cross(a[:, 1] - a[:, 0], a[:, 2] - a[:, 0]), axis=1).sum()
        scale = max(abs(np.linalg.det(np.array(r).reshape(3, 4)[:, :3])) ** (1 / 3) for r in m['rows'])
        u = np.fromfile(uvdir / f'{m["job"]}.uv', '<f4').reshape(-1, 3, 2)
        used = 0.5 * np.abs((u[:, 1, 0] - u[:, 0, 0]) * (u[:, 2, 1] - u[:, 0, 1]) - (u[:, 2, 0] - u[:, 0, 0]) * (u[:, 1, 1] - u[:, 0, 1])).sum()
        need[m['job']] = math.sqrt(area * scale * scale / max(used, 1e-6))

    def sizes(density):
        density = min(density, args.max_density)
        return {j: int(min(args.max_mesh, max(args.min_mesh, 2 ** math.ceil(math.log2(max(1.0, n * density)))))) for j, n in need.items()}

    budget = args.pages * P * P
    lo, hi = 1e-4, 1e4
    for _ in range(60):  # the largest density whose squares fit the page budget
        mid = math.sqrt(lo * hi)
        lo, hi = (mid, hi) if sum(s * s for s in sizes(mid).values()) <= budget else (lo, mid)
    size = sizes(lo)
    # Power-of-two squares in decreasing size fill each page in Z order without gaps.
    order = sorted(size, key=lambda j: (-size[j], j))
    place, page, cursor = {}, 0, 0
    unit = args.min_mesh
    cells = (P // unit) ** 2
    for j in order:
        n = (size[j] // unit) ** 2
        if cursor + n > cells:
            page, cursor = page + 1, 0
        k, x, y = cursor, 0, 0
        for bit in range(16):  # Morton decode of the cell index
            x |= ((k >> (2 * bit)) & 1) << bit
            y |= ((k >> (2 * bit + 1)) & 1) << bit
        place[j] = [page, x * unit, y * unit, size[j]]
        cursor += n
    layout_file.write_text(json.dumps({'density': min(lo, args.max_density), 'pages': page + 1, 'place': place}))
layout = json.loads(layout_file.read_text())
place = {int(j): v for j, v in layout['place'].items()}
pages = layout['pages']
step(f'{pages} pages of {P}x{P}, {layout["density"]:.1f} texels per metre (meshes capped at {args.max_mesh})')


def atlas_uv(m):
    """Per triangle (in geo order) page coordinates: the mesh's 0-1 unwrap inset by one texel in its square."""
    page, x, y, s = place[m['job']]
    u = np.fromfile(uvdir / f'{m["job"]}.uv', '<f4').reshape(-1, 3, 2).astype(np.float64)
    u = np.clip(u, 0, 1)
    return page, np.stack([(x + 1 + u[..., 0] * (s - 2)) / P, (y + 1 + u[..., 1] * (s - 2)) / P], -1)


# ---- 4. geometry shaders -----------------------------------------------------------------------
TYPES = {1: 'uint', 2: 'int', 3: 'float'}
MODIFIERS = {'linear': '', 'nointerpolation': 'nointerpolation ', 'noperspective': 'noperspective ', 'centroid': 'centroid ',
             'linearCentroid': 'centroid ', 'noperspectiveCentroid': 'noperspective centroid '}
# The GS outputs must keep the original VS outputs' interpolation modes (a float the VS marks
# nointerpolation must stay so, or the PSO is rejected): read them from each VS's DXIL.
interp_file = work / 'interpolation.json'
if not interp_file.exists():
    step('read VS interpolation modes')
    def modes(vs):
        text = run([DXC, '-dumpbin', work / 'shaders' / f'{vs}.vs.dxil'])
        lines = text.splitlines()
        i = next(k for k, l in enumerate(lines) if l.strip() == '; Output signature:' and 'InterpMode' in lines[k + 2])
        out = {}
        for l in lines[i + 4:]:
            if l.strip() == ';':
                break
            name, index, mode = l[2:].split()[:3]
            out[f'{name}{index}'] = mode
        return vs, out
    with cf.ThreadPoolExecutor(args.workers) as ex:
        interp = dict(ex.map(modes, sorted({g['vs'] for m in meshes for g in m['groups']})))
    interp_file.write_text(json.dumps(interp))
interp = json.loads(interp_file.read_text())


def gs_source(signature, table, first, modes):
    fields = []
    for n, (sem, index, reg, mask, ctype, _) in enumerate(signature):
        width = mask.bit_length()
        if reg != n or mask != (1 << width) - 1:
            raise ValueError(f'unsupported VS output packing {signature}')
        base = TYPES[ctype] if sem != 'SV_Position' else 'float'
        mode = modes.get(f'{sem}{index}', 'linear') if sem != 'SV_Position' else 'linear'
        if mode not in MODIFIERS:
            raise ValueError(f'unsupported interpolation mode {mode} in {signature}')
        flat = base != 'float' or mode == 'nointerpolation'
        fields.append((f'f{n}', MODIFIERS[mode] + base + (str(width) if width > 1 else ''),
                       'SV_Position' if sem == 'SV_Position' else f'{sem}{index}', flat))
    pos = next(f[0] for f in fields if f[2] == 'SV_Position')
    body = '\n'.join(f'    {t} {n} : {s};' for n, t, s, flat in fields)
    mix = '\n'.join((f'    o.{n} = v[0].{n};' if flat else f'    o.{n} = w.x * v[0].{n} + w.y * v[1].{n} + w.z * v[2].{n};')
                    for n, _, _, flat in fields if n != pos)
    words = np.asarray(table, np.uint32).ravel()
    words = np.concatenate([words, np.zeros((-len(words)) % 4, np.uint32)])
    rows = ','.join(f'uint4({a},{b},{c},{d})' for a, b, c, d in words.reshape(-1, 4))
    count = len(table)
    return f'''struct V {{
{body}
}};
static const uint4 kT[{len(words) // 4}] = {{ {rows} }};
static const float kSize = {P}.0;
uint word(uint i) {{ uint4 r = kT[i >> 2]; uint k = i & 3; return k == 0 ? r.x : k == 1 ? r.y : k == 2 ? r.z : r.w; }}
float2 unpack(uint w) {{ return float2(w & 0xFFFF, w >> 16) / 65535.0; }}
V mixv(V v[3], float3 w, float2 uv, float z) {{
    V o;
{mix}
    o.{pos} = float4(uv * 2 - 1, z, 1);
    return o;
}}
[maxvertexcount(6)]
void main(triangle V v[3], uint id : SV_PrimitiveID, inout TriangleStream<V> s) {{
    if (id < {first} || id >= {first + count}) return;
    uint i = (id - {first}) * 3;
    uint a = word(i);
    if (a == 0xFFFFFFFF) return;
    float2 t[3] = {{ unpack(a), unpack(word(i + 1)), unpack(word(i + 2)) }};
    float2 q0 = t[0] * kSize, q1 = t[1] * kSize, q2 = t[2] * kSize;
    float la = length(q1 - q2), lb = length(q2 - q0), lc = length(q0 - q1), per = la + lb + lc;
    float2 e1 = q1 - q0, e2 = q2 - q0;
    float area = abs(e1.x * e2.y - e1.y * e2.x) * 0.5;
    if (per <= 0 || area <= 0) return;
    float3 ib = float3(la, lb, lc) / per;
    float k = min(1 + 2.0 / max(2 * area / per, 1e-4), 24);
    float2 inc = ib.x * t[0] + ib.y * t[1] + ib.z * t[2];
    [unroll] for (int j = 0; j < 3; ++j) {{
        float3 e = float3(j == 0, j == 1, j == 2);
        s.Append(mixv(v, ib + k * (e - ib), inc + k * (t[j] - inc), 0.1));
    }}
    s.RestartStrip();
    [unroll] for (int j = 0; j < 3; ++j) s.Append(mixv(v, float3(j == 0, j == 1, j == 2), t[j], 0.9));
}}
'''


def write_shaders(m):
    """HLSL for every group and chunk of one mesh; returns the paths still to compile."""
    page, uv = atlas_uv(m)
    gsdir = work / 'pages' / f'{page:03d}' / 'gs'
    _, _, _, groups = geometry(m)
    q = np.clip(np.round(uv * 65535), 0, 65535).astype(np.uint32)
    packed = q[..., 0] | (q[..., 1] << 16)  # [triangles, 3]
    pending, offset = [], 0
    for g, (tris, prims, odd) in zip(m['groups'], groups):
        tri_words = packed[offset:offset + len(tris)]
        offset += len(tris)
        # The GS receives odd strip triangles as (n, n+2, n+1); they are stored as (n+1, n, n+2).
        table = np.full((len(prims), 3), 0xFFFFFFFF, np.uint32)
        ok = prims >= 0
        rows = tri_words[prims[ok]]
        flip = odd[ok].astype(bool)
        rows[flip] = rows[flip][:, [1, 2, 0]]
        table[ok] = rows
        for c, first in enumerate(range(0, len(prims), CHUNK)):
            dst = gsdir / f'{m["job"]}_{g["group"]}_{c}.gs.dxil'
            if dst.exists():
                continue
            src = dst.with_suffix('').with_suffix('.hlsl')
            src.write_text(gs_source(g['signature'], table[first:first + CHUNK], first, interp[g['vs']]))
            pending.append(src)
    return pending


def compile_one(src):
    dst = src.with_name(src.stem + '.gs.dxil')
    r = subprocess.run([str(DXC), '-T', 'gs_6_0', '-E', 'main', '-O1', str(src), '-Fo', str(src.with_suffix('.tmp'))],
                       capture_output=True, text=True)
    if r.returncode:
        return f'{src.name}: {r.stderr[-400:]}'
    src.with_suffix('.tmp').replace(dst)
    src.unlink()
    return None


for k in range(pages):
    (work / 'pages' / f'{k:03d}' / 'gs').mkdir(parents=True, exist_ok=True)
for k in range(pages):  # the bake checks each job number against the dump's mesh tag
    (work / 'pages' / f'{k:03d}' / 'gs' / 'jobs.txt').write_text(''.join(f'{m["job"]} {m["tag"]} {m["bake_row"]}\n' for m in meshes if place[m['job']][0] == k))
step('write geometry shaders')
with cf.ThreadPoolExecutor(args.workers) as ex:
    sources = [s for lst in ex.map(write_shaders, meshes) for s in lst]
if sources:
    step(f'compile {len(sources)} geometry shaders')
    with cf.ThreadPoolExecutor(args.workers) as ex:
        failures = [f for f in ex.map(compile_one, sources) if f]
    if failures:
        sys.exit(f'{len(failures)} shaders failed:\n' + '\n'.join(failures[:5]))

# ---- 5. bake -----------------------------------------------------------------------------------
by_page = {}
for m in meshes:
    by_page.setdefault(place[m['job']][0], []).append(m)
for k in range(pages):
    pdir = work / 'pages' / f'{k:03d}'
    if (pdir / 'tex' / 'opaque_base_color.png').exists():
        continue
    group = by_page[k]
    # The camera stands near the page's first placements (推定: the shaders' view-distance terms).
    centre = np.mean([m['bake_at'] for m in group], 0)
    eye, look = centre + np.array([4.0, -4.0, 3.0]), centre
    step(f'bake page {k + 1}/{pages}: {len(group)} meshes')
    log = run([NIMSHADE, bubble, pdir / 'render', '--size', f'{P}x{P}', *MAP_FLAGS, '--eye', ','.join(f'{v:.3f}' for v in eye),
               '--look', ','.join(f'{v:.3f}' for v in look), '--no-taa', '--no-aa', '--no-ssr', '--no-auto-exposure',
               '--no-environment', '--dump-lighting'], env={'NIM_MAP_BAKE_DIR': str(pdir / 'gs')}, log=f'bake{k:03d}.log')
    z = np.fromfile(pdir / 'render' / 'lighting-depth.bin', '<f4').reshape(P, P)
    np.save(pdir / 'coverage.npy', z)
    for n in ('gbuffer0_albedo', 'gbuffer1_smoothness', 'gbuffer2', 'gbuffer1_normal'):
        shutil.copy(pdir / 'render' / f'{n}.png', pdir / f'{n}.png')
    run([sys.executable, '-I', TOOLS / 'finalize.py', pdir, pdir / 'tex'])
    shutil.rmtree(pdir / 'render')

# Coverage: the share of each mesh's triangles whose bake reached the page (centroid or a corner).
step('check coverage')
missed, total = 0, 0
worst = []
cov = {}
for m in meshes:
    page, uv = atlas_uv(m)
    if page not in cov:
        cov[page] = np.load(work / 'pages' / f'{page:03d}' / 'coverage.npy') > 0
    c = cov[page]
    pts = np.concatenate([uv.mean(1, keepdims=True), 0.8 * uv + 0.2 * uv.mean(1, keepdims=True)], 1)
    px = np.clip((pts[..., 0] * P).astype(int), 0, P - 1)
    py = np.clip(((1 - pts[..., 1]) * P).astype(int), 0, P - 1)
    hit = c[py, px].any(1)
    missed += int((~hit).sum()); total += len(hit)
    if (~hit).mean() > 0.5:
        worst.append((m['tag'], int((~hit).sum()), len(hit)))
step(f'bake coverage: {total - missed} of {total} triangles ({missed} missed); meshes mostly unbaked: {len(worst)}')
(work / 'coverage.json').write_text(json.dumps({'missed': missed, 'total': total, 'unbaked_meshes': worst}, indent=1))

# ---- 6. FBX ------------------------------------------------------------------------------------
out.mkdir(parents=True, exist_ok=True)
(out / 'textures').mkdir(exist_ok=True)


def deliver(k):
    """The page's textures the material reads: base colour (RGB), roughness, and metallic / emission
    colour only when the page has any (5 and 85 of the hangar's 128 pages). Blender keeps every image
    at 4 bytes a texel whatever its channels, so the all-black images were a third of the memory.
    Occlusion and the world-normal reference stay in the work folder: the material has no input
    for them."""
    from PIL import Image
    tex = work / 'pages' / f'{k:03d}' / 'tex'
    dst = lambda n: out / 'textures' / f'page{k:03d}_{n}.png'
    src = tex / 'opaque_base_color.png'
    base = dst('base_color')
    if base.exists() and base.stat().st_mtime >= src.stat().st_mtime and Image.open(base).mode == 'RGB':
        return  # delivered already (earlier runs wrote RGBA and every image)
    Image.open(src).convert('RGB').save(dst('base_color'))
    shutil.copy(tex / 'opaque_roughness.png', dst('roughness'))
    for n, mode in (('metallic', 'L'), ('emission_color', 'RGB')):
        if Image.open(tex / f'opaque_{n}.png').convert(mode).getbbox():
            shutil.copy(tex / f'opaque_{n}.png', dst(n))
        else:
            dst(n).unlink(missing_ok=True)


step('write textures')
with cf.ThreadPoolExecutor(args.workers) as ex:
    list(ex.map(deliver, range(pages)))
keep = {f'page{k:03d}_{n}.png' for k in range(pages) for n in ('base_color', 'roughness', 'metallic', 'emission_color')}
for f in (out / 'textures').glob('page*.png'):  # earlier layouts' textures (7 images a page)
    if f.name not in keep:
        f.unlink()
fbx = out / f'{name}.fbx'
# The FBX holds geometry, UVs and texture paths only: a rebake of some pages needs no new FBX.
newest = max(layout_file.stat().st_mtime, (TOOLS / 'map_fbx.py').stat().st_mtime)
if not fbx.exists() or fbx.stat().st_mtime < newest:
    step('write FBX')
    report = run([BLENDER, '-b', '--factory-startup', '--python', TOOLS / 'map_fbx.py', '--', work, out, name, P,
                  args.merge_tris, args.cell], log='fbx.log')
    print('\n'.join(l for l in report.splitlines() if l.startswith(('instanced', 'cells', 'wrote'))))
if not args.no_verify:
    step('verify FBX')
    report = run([BLENDER, '-b', '--factory-startup', '--python', TOOLS / 'map_verify.py', '--', work, fbx], log='verify.log')
    print('\n'.join(l for l in report.splitlines() if l.startswith(('objects', 'placements', 'meshes', 'materials', 'instanced', 'cells', 'BakedUV'))))
step(f'wrote {out}')
