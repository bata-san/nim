#include "map_export.hpp"
#include "nim/content/tfx.hpp"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <format>
#include <fstream>
#include <iomanip>
#include <iterator>
#include <print>
#include <stdexcept>
#include <unordered_map>

namespace nim::map_export {
namespace fs = std::filesystem;
namespace {

float half_to_float(uint16_t h) {
    const uint32_t s = uint32_t(h >> 15) << 31, e = (h >> 10) & 0x1F, m = h & 0x3FF;
    uint32_t bits;
    if (e == 0) {
        if (!m) bits = s;
        else {  // subnormal
            float f = std::ldexp(float(m), -24);
            return s ? -f : f;
        }
    } else if (e == 31) bits = s | 0x7F800000 | (m << 13);
    else bits = s | ((e + 112) << 23) | (m << 13);
    return std::bit_cast<float>(bits);
}

// One vertex element in a DXGI format the exporter understands (nullopt: not decoded).
std::optional<std::array<float, 4>> decode(uint32_t format, const uint8_t* p) {
    std::array<float, 4> v{0, 0, 0, 1};
    auto sn16 = [&](int i) { int16_t x; std::memcpy(&x, p + i * 2, 2); return std::max(-1.0f, x / 32767.0f); };
    auto un16 = [&](int i) { uint16_t x; std::memcpy(&x, p + i * 2, 2); return x / 65535.0f; };
    auto f16 = [&](int i) { uint16_t x; std::memcpy(&x, p + i * 2, 2); return half_to_float(x); };
    auto f32 = [&](int i) { float x; std::memcpy(&x, p + i * 4, 4); return x; };
    switch (format) {
    case 2: for (int i = 0; i < 4; ++i) v[i] = f32(i); return v;            // R32G32B32A32_FLOAT
    case 6: for (int i = 0; i < 3; ++i) v[i] = f32(i); return v;            // R32G32B32_FLOAT
    case 16: for (int i = 0; i < 2; ++i) v[i] = f32(i); return v;           // R32G32_FLOAT
    case 10: for (int i = 0; i < 4; ++i) v[i] = f16(i); return v;           // R16G16B16A16_FLOAT
    case 11: for (int i = 0; i < 4; ++i) v[i] = un16(i); return v;          // R16G16B16A16_UNORM
    case 13: for (int i = 0; i < 4; ++i) v[i] = sn16(i); return v;          // R16G16B16A16_SNORM
    case 34: for (int i = 0; i < 2; ++i) v[i] = f16(i); return v;           // R16G16_FLOAT
    case 35: for (int i = 0; i < 2; ++i) v[i] = un16(i); return v;          // R16G16_UNORM
    case 37: for (int i = 0; i < 2; ++i) v[i] = sn16(i); return v;          // R16G16_SNORM
    case 28: for (int i = 0; i < 4; ++i) v[i] = p[i] / 255.0f; return v;    // R8G8B8A8_UNORM
    case 31: for (int i = 0; i < 4; ++i) v[i] = std::max(-1.0f, int8_t(p[i]) / 127.0f); return v;  // R8G8B8A8_SNORM
    default: return std::nullopt;
    }
}

struct Element { uint32_t buffer = 0, offset = 0, format = 0; };
std::optional<Element> find_element(const std::vector<InputElement>& layout, const char* semantic, uint32_t index) {
    std::array<uint32_t, 8> offsets{};
    for (const auto& e : layout) {
        if (e.buffer >= offsets.size()) continue;
        if (!e.instanced && _stricmp(e.semantic, semantic) == 0 && e.semantic_index == index)
            return Element{e.buffer, offsets[e.buffer], e.dxgi_format};
        offsets[e.buffer] += e.size;
    }
    return std::nullopt;
}

void json_string(std::ostream& o, std::string_view s) {
    o << '"';
    for (char c : s) {
        if (c == '"' || c == '\\') o << '\\';
        o << c;
    }
    o << '"';
}

struct Writer {
    std::vector<float> pos, nrm, uv;
    bool has_normal = true, has_uv = true;
};

}  // namespace

bool exported_group(const PreparedMesh::Group& g) {
    return g.stage == 0 && (g.lod_mask & 1) && !g.decal_volume && (g.part.primitive_type == 5 || g.part.primitive_type == 3);
}

void dump(const fs::path& dir, std::span<const std::optional<PreparedMesh>> prepared, std::span<const Source> sources,
          const std::vector<std::vector<InputElement>>& layouts) {
    fs::create_directories(dir / "geo");
    std::ofstream manifest(dir / "manifest.json");
    manifest << std::setprecision(9);
    manifest << "{\"meshes\":[\n";
    const char* mesh_sep = "";
    size_t meshes = 0, triangles = 0, groups_total = 0, skipped_groups = 0;
    for (size_t j = 0; j < prepared.size(); ++j) {
        if (!prepared[j] || !sources[j].mesh) continue;
        const PreparedMesh& m = *prepared[j];
        const Source& src = sources[j];
        // Static meshes: t2 mesh block (+80): offset.xyz, scale, uv scale, uv offset.xy.
        std::array<float, 8> mb{0, 0, 0, 1, 1, 0, 0, 0};
        if (m.instance.size() >= 112) std::memcpy(mb.data(), m.instance.data() + 80, 32);
        // Per buffer set: decoded vertices, shared by the groups that use the set.
        std::map<uint32_t, uint32_t> set_base;  // buffer set -> first vertex in the mesh
        Writer w;
        struct GroupOut {
            size_t index;
            std::vector<uint32_t> tris;
            std::vector<int32_t> prims;
            std::vector<uint8_t> odd;
            std::vector<ShaderInput> sig;
        };
        std::vector<GroupOut> outs;
        for (size_t gi = 0; gi < m.groups.size(); ++gi) {
            const auto& g = m.groups[gi];
            if (!exported_group(g)) continue;
            ++groups_total;
            const auto& b = m.buffers.at(g.buffers);
            if (b.vb0.stride == 0) { ++skipped_groups; continue; }
            const size_t vcount = b.vb0.data.size() / b.vb0.stride;
            auto [base_it, fresh] = set_base.try_emplace(g.buffers, uint32_t(w.pos.size() / 3));
            if (fresh) {
                const auto& layout = layouts.at(g.input_layout);
                const auto normal = find_element(layout, "NORMAL", 0);
                const auto texcoord = find_element(layout, "TEXCOORD", 0);
                auto stream = [&](const Element& e) -> const VertexBuffer* { return e.buffer == 0 ? &b.vb0 : e.buffer == 1 && b.vb1.stride ? &b.vb1 : nullptr; };
                for (size_t v = 0; v < vcount; ++v) {
                    const uint8_t* p = b.vb0.data.data() + v * b.vb0.stride;
                    std::array<float, 3> q{};
                    if (src.kind == 't') {
                        // Terrain VS: ((pos.xy + offset.xy) / 64, (pos.z + offset.z + (pos.w + offset.w) * 65536) / 8192).
                        const auto& off = g.own_cbuffers.at({ShaderStage::Vertex, 11}).at(0);
                        int16_t r[4];
                        std::memcpy(r, p, 8);
                        q = {(r[0] + off[0]) / 64.0f, (r[1] + off[1]) / 64.0f, (r[2] + off[2] + (r[3] + off[3]) * 65536.0f) / 8192.0f};
                    } else if (b.float_positions) {
                        std::memcpy(q.data(), p, 12);
                    } else {
                        int16_t r[3];
                        std::memcpy(r, p, 6);
                        for (int k = 0; k < 3; ++k) {
                            const float s = std::max(-1.0f, r[k] / 32767.0f);
                            q[k] = src.kind == 'e' ? s * m.model_cb[4][k] + m.model_cb[5][k] : s * mb[3] + mb[k];
                        }
                    }
                    w.pos.insert(w.pos.end(), q.begin(), q.end());
                    std::optional<std::array<float, 4>> n, t;
                    if (normal) if (const auto* vb = stream(*normal); vb && (v + 1) * vb->stride <= vb->data.size())
                        n = decode(normal->format, vb->data.data() + v * vb->stride + normal->offset);
                    if (texcoord && src.kind != 't') if (const auto* vb = stream(*texcoord); vb && (v + 1) * vb->stride <= vb->data.size())
                        t = decode(texcoord->format, vb->data.data() + v * vb->stride + texcoord->offset);
                    if (b.float_positions) n.reset();
                    w.has_normal &= n.has_value();
                    w.has_uv &= t.has_value();
                    w.nrm.insert(w.nrm.end(), {n ? (*n)[0] : 0, n ? (*n)[1] : 0, n ? (*n)[2] : 1});
                    std::array<float, 2> tc{t ? (*t)[0] : 0, t ? (*t)[1] : 0};
                    if (t && src.kind == 'e') tc = {tc[0] * m.model_cb[6][0] + m.model_cb[6][2], tc[1] * m.model_cb[6][1] + m.model_cb[6][3]};
                    else if (t) tc = {tc[0] * mb[4] + mb[5], tc[1] * mb[4] + mb[6]};
                    w.uv.insert(w.uv.end(), tc.begin(), tc.end());
                }
            }
            const uint32_t base = base_it->second;
            GroupOut out{gi};
            out.sig = shader_outputs(g.vs);
            if (std::getenv("NIM_MAP_EXPORT_SHADERS")) {  // diagnostics: the original VS / PS of every group
                fs::create_directories(dir / "shaders");
                for (const auto& [code, tag, stage] : {std::tuple{&g.vs, g.info.vs, "vs"}, std::tuple{&g.ps, g.info.ps, "ps"}}) {
                    const auto path = dir / "shaders" / std::format("{}.{}.dxil", tag.str(), stage);
                    if (!fs::exists(path)) std::ofstream(path, std::ios::binary).write(reinterpret_cast<const char*>(code->data()), std::streamsize(code->size()));
                }
            }
            const auto& ib = b.ib;
            const size_t count = ib.data.size() / (ib.is_32bit ? 4 : 2);
            auto index = [&](size_t i) -> uint32_t {
                return ib.is_32bit ? reinterpret_cast<const uint32_t*>(ib.data.data())[i] : reinterpret_cast<const uint16_t*>(ib.data.data())[i];
            };
            const uint32_t cut = ib.is_32bit ? 0xFFFFFFFFu : 0xFFFFu;
            auto valid = [&](uint32_t v) { return v < vcount; };
            const size_t first = g.part.index_start, end = std::min<size_t>(count, first + g.part.index_count);
            if (g.part.primitive_type == 5) {
                // SV_PrimitiveID counts every strip triangle the input assembler forms, degenerate
                // ones included; restarts begin a new strip (tools/fbx/tris.py).
                size_t start = first;
                for (size_t i = first; i < end; ++i) {
                    const uint32_t c = index(i);
                    if (c == cut) { start = i + 1; continue; }
                    if (i - start < 2) continue;
                    const uint32_t a = index(i - 2), bb = index(i - 1);
                    const bool odd = (i - start) % 2 == 1;
                    out.odd.push_back(odd);
                    if (a == bb || a == c || bb == c || !valid(a) || !valid(bb) || !valid(c)) { out.prims.push_back(-1); continue; }
                    out.prims.push_back(int32_t(out.tris.size() / 3));
                    if (!odd) out.tris.insert(out.tris.end(), {base + a, base + bb, base + c});
                    else out.tris.insert(out.tris.end(), {base + bb, base + a, base + c});
                }
            } else {
                for (size_t i = first; i + 2 < end; i += 3) {
                    const uint32_t a = index(i), bb = index(i + 1), c = index(i + 2);
                    out.odd.push_back(0);
                    if (a == bb || a == c || bb == c || !valid(a) || !valid(bb) || !valid(c)) { out.prims.push_back(-1); continue; }
                    out.prims.push_back(int32_t(out.tris.size() / 3));
                    out.tris.insert(out.tris.end(), {base + a, base + bb, base + c});
                }
            }
            if (out.tris.empty()) continue;
            triangles += out.tris.size() / 3;
            outs.push_back(std::move(out));
        }
        if (outs.empty()) continue;
        ++meshes;
        // geo/<job>.bin: u32 vertices, u32 flags (1 normals, 2 uv); f32 pos[3V] (object space),
        // [f32 normal[3V]], [f32 uv[2V]]; per group: u32 tris, u32 prims, u32 tri[3T], i32 prim[P], u8 odd[P].
        std::ofstream bin(dir / "geo" / std::format("{}.bin", j), std::ios::binary);
        auto put = [&](const void* p, size_t n) { bin.write(reinterpret_cast<const char*>(p), std::streamsize(n)); };
        const uint32_t vertices = uint32_t(w.pos.size() / 3), flags = (w.has_normal ? 1u : 0u) | (w.has_uv ? 2u : 0u);
        put(&vertices, 4);
        put(&flags, 4);
        put(w.pos.data(), w.pos.size() * 4);
        if (w.has_normal) put(w.nrm.data(), w.nrm.size() * 4);
        if (w.has_uv) put(w.uv.data(), w.uv.size() * 4);
        for (const auto& o : outs) {
            const uint32_t t = uint32_t(o.tris.size() / 3), p = uint32_t(o.prims.size());
            put(&t, 4);
            put(&p, 4);
            put(o.tris.data(), o.tris.size() * 4);
            put(o.prims.data(), o.prims.size() * 4);
            put(o.odd.data(), o.odd.size());
        }
        if (!bin) throw std::runtime_error("map export: geometry write failed");
        manifest << mesh_sep << "{\"job\":" << j << ",\"kind\":\"" << src.kind << "\",\"tag\":\"" << m.tag.str() << "\",\"vertices\":" << vertices
                 << ",\"rows\":[";
        mesh_sep = ",\n";
        for (size_t r = 0; r < src.rows.size(); ++r) {
            manifest << (r ? ",[" : "[");
            for (size_t k = 0; k < 12; ++k) manifest << (k ? "," : "") << src.rows[r][k];
            manifest << ']';
        }
        manifest << "],\"groups\":[";
        for (size_t k = 0; k < outs.size(); ++k) {
            const auto& o = outs[k];
            const auto& g = m.groups[o.index];
            manifest << (k ? "," : "") << "{\"group\":" << o.index << ",\"part\":" << g.info.part << ",\"technique\":\"" << g.info.technique.str()
                     << "\",\"vs\":\"" << g.info.vs.str() << "\",\"ps\":\"" << g.info.ps.str() << "\",\"tris\":" << o.tris.size() / 3
                     << ",\"prims\":" << o.prims.size() << ",\"signature\":[";
            for (size_t s = 0; s < o.sig.size(); ++s) {
                const auto& e = o.sig[s];
                manifest << (s ? "," : "") << "[";
                json_string(manifest, e.semantic);
                manifest << ',' << e.index << ',' << e.reg << ',' << int(e.component_mask) << ',' << int(e.component_type) << ','
                         << (e.never_written ? 1 : 0) << ']';
            }
            manifest << "]}";
        }
        manifest << "]}";
    }
    manifest << "\n]}\n";
    if (!manifest) throw std::runtime_error("map export: manifest write failed");
    std::println("map export dump: {} meshes, {} groups ({} skipped), {} triangles -> {}", meshes, groups_total, skipped_groups, triangles,
                 dir.string());
}

Bake::Bake(const fs::path& page) {
    for (const auto& e : fs::directory_iterator(page)) {
        const auto name = e.path().filename().string();
        if (!name.ends_with(".gs.dxil")) continue;
        size_t job = 0, group = 0, chunk = 0;
        if (std::sscanf(name.c_str(), "%zu_%zu_%zu.gs.dxil", &job, &group, &chunk) != 3) continue;
        files_[job].emplace_back(group, chunk, e.path());
    }
    for (auto& [job, list] : files_) std::ranges::sort(list);
    // jobs.txt ("job tag row" per line): the mesh each job number stood for in the dump, and the
    // placement to draw it at.
    std::ifstream jobs(page / "jobs.txt");
    for (size_t job; jobs >> job;) jobs >> tags_[job] >> rows_[job];
}

bool Bake::apply(PreparedMesh& mesh, size_t job) const {
    const auto it = files_.find(job);
    if (it == files_.end()) return false;
    if (const auto tag = tags_.find(job); tag == tags_.end() || tag->second != mesh.tag.str())
        throw std::runtime_error(std::format("map bake: job {} is {} here but {} in the dump", job, mesh.tag.str(),
                                             tag == tags_.end() ? "missing" : tag->second));
    std::vector<PreparedMesh::Group> groups;
    for (const auto& [group, chunk, path] : it->second) {
        if (group >= mesh.groups.size() || !exported_group(mesh.groups[group]))
            throw std::runtime_error(std::format("map bake: job {} group {} is not an exported group of {}", job, group, mesh.tag.str()));
        std::ifstream f(path, std::ios::binary);
        auto g = mesh.groups[group];
        g.bake_gs.assign(std::istreambuf_iterator<char>(f), std::istreambuf_iterator<char>());
        groups.push_back(std::move(g));
    }
    mesh.groups = std::move(groups);
    mesh.attachments.clear();
    return true;
}

}  // namespace nim::map_export
