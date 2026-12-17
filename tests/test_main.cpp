// Unit tests that do not need a game install.
#include "nim/content/animation.hpp"
#include "nim/render/preview_regions.hpp"
#include "nim/render/skin_precision.hpp"
#include "nim/content/asset_tags.hpp"
#include "nim/content/audio.hpp"
#include "nim/content/map_audio.hpp"
#include "nim/content/codex.hpp"
#include "nim/content/usm.hpp"
#include "nim/content/movies.hpp"
#include "nim/content/map.hpp"
#include "nim/content/tfx_vm.hpp"
#include "nim/content/tfx.hpp"
#include "nim/content/weather.hpp"
#include "nim/content/wwise.hpp"
#include "nim/core/binary.hpp"
#include "nim/core/tag_hash.hpp"
#include "nim/core/tag_reader.hpp"
#include "nim/sim/ai.hpp"
#include "ui_text.hpp"

#include <algorithm>
#include <cstdio>
#include <string>
#include <cmath>
#include <cstring>
#include <vector>

using namespace nim;

static int g_failures = 0;
#define CHECK(cond)                                                          \
    do {                                                                     \
        if (!(cond)) {                                                       \
            std::fprintf(stderr, "%s:%d: CHECK(%s) failed\n", __FILE__, __LINE__, #cond); \
            ++g_failures;                                                    \
        }                                                                    \
    } while (0)

int main() {
    {
        // Package order: every face of mip 0, then every face of mip 1 in the resident entry.
        Texture t;
        t.dxgi_format = 95; // BC6H
        t.width = t.height = 8;
        t.array_size = 6;
        t.mip_count = 2;
        std::vector<uint8_t> tail;
        for (uint8_t face = 0; face < 6; ++face) {
            t.data.insert(t.data.end(), 64, face);
            tail.insert(tail.end(), 16, uint8_t(10 + face));
        }
        unpack_texture_mips(t, tail);
        CHECK(t.mip_count == 2 && t.data.size() == 480);
        for (size_t i = 0; i < t.data.size(); ++i)
            CHECK(t.data[i] == i / 80 + (i % 80 >= 64 ? 10 : 0));
        CHECK(texture_slice(t, 4).data == std::vector<uint8_t>(64, 4));
        CHECK(texture_slice(t, 2, 4).data == std::vector<uint8_t>(16, 12));
        Texture flat;
        flat.dxgi_format = 72;
        flat.width = flat.height = 8;
        flat.mip_count = 4;
        flat.data.resize(32);
        unpack_texture_mips(flat, std::vector<uint8_t>(24, 1));
        CHECK(flat.mip_count == 4 && flat.data[31] == 0 && flat.data[55] == 1);
        Texture volume;
        volume.dxgi_format = 61;
        volume.width = volume.height = volume.depth = 4;
        volume.mip_count = 3;
        volume.data.resize(64 + 8 + 1);
        unpack_texture_mips(volume);
        CHECK(volume.mip_count == 3);
        volume.data[32] = 123;
        CHECK(texture_slice(volume, 2, 2).data == std::vector<uint8_t>({123,0,0,0}));
    }
    // Map exclusions select only tags belonging to the loaded package layout.
    CHECK(is_hidden_map_model(TagHash(0x80B07D64), false));
    CHECK(!is_hidden_map_model(TagHash(0x80B07D64), true));
    CHECK(is_hidden_map_model(TagHash(0x80B3DA72), true));
    CHECK(!is_hidden_map_model(TagHash(0x80B3DA72), false));
    CHECK(!is_hidden_map_model(TagHash{}, true));
    // Particle-specific field operands must not be consumed as material TFX opcodes.
    {
        std::vector<uint8_t> definition(0x180);
        const auto write = [&](size_t offset, auto value) {
            std::memcpy(definition.data() + offset, &value, sizeof(value));
        };
        write(0x128, uint32_t{0x811C9DC5});
        write(0x58, uint64_t{7});
        write(0x60, uint64_t{0x100});
        write(0x78, uint16_t{3});
        write(0x80, uint16_t{4});
        write(0x160, uint64_t{7});
        write(0x168, uint32_t{0x80800009});
        const std::array<uint8_t, 7> code{0x42, 1, 0, 0x4D, 1, 2, 7};
        std::copy(code.begin(), code.end(), definition.begin() + 0x170);
        const auto program = read_particle_expression_program(definition);
        CHECK(program.instructions.size() == 2);
        if (program.instructions.size() == 2) {
            const auto& field = program.instructions[1];
            CHECK(field.offset == 3 && field.operand_count == 3 && field.operands[2] == 7);
        }
        CHECK(program.sections[0].instruction_count == 1);
        CHECK(program.sections[1].byte_count == 0);
        CHECK(program.sections[4].byte_offset == 3 && program.sections[4].first_instruction == 1);
        CHECK(program.sections[4].byte_count == 4 && program.sections[4].instruction_count == 1);
        const auto rejects_definition = [&] {
            try {
                read_particle_expression_program(definition);
            } catch (const std::runtime_error&) {
                return true;
            }
            return false;
        };
        write(0x80, uint16_t{3});
        CHECK(rejects_definition());  // declared lengths leave one byte outside the sections
        write(0x78, uint16_t{4});
        CHECK(rejects_definition());  // the section boundary falls within a field instruction
    }

    {
        DynamicModelMaterials m;
        m.technique_map = {{3, 0, 0}, {3, 3, 0}};
        m.permutation_count = 3;
        m.default_permutation = 2;
        m.techniques = {TagHash(1), TagHash(2), TagHash(), TagHash(), TagHash(3), TagHash(4)};
        CHECK(preview_material_permutation(m, {0, 1}) == 1);
        CHECK(preview_material_permutation(m, {1}) == 2);
        CHECK(preview_material_permutation(m, {7}) == 2);
    }
    {
        const std::vector<uint8_t> program{
            0x42, 0, 0, 0x54, 0x13, 1,
            0x42, 0, 0, 0x42, 1, 0, 0x42, 2, 0, 0x42, 3, 0, 0x56, 0x1B, 1,
        };
        const std::vector<float4> k{{1}, {2}, {3}, {4}};
        std::vector<float4> out(287);
        auto decoded = decode_heap_tfx(program);
        CHECK(run_tfx(decoded.values, k, out).unsupported.empty());
        CHECK(out[275] == k[0]);
        CHECK(out[19] == float4{} && out[27] == float4{});
        for (size_t i = 0; i < 4; ++i) CHECK(out[283 + i] == k[i]);
        bool truncated = false, overflow = false;
        try { decode_heap_tfx(std::span(program).first(program.size() - 1)); }
        catch (const std::runtime_error&) { truncated = true; }
        try { run_tfx(decoded.values, k, std::span(out).first(286)); }
        catch (const std::runtime_error&) { overflow = true; }
        CHECK(truncated && overflow);
    }

    // Direct heap writes use 16-bit operands and do not enter the numeric VM.
    {
        const std::vector<uint8_t> program{
            0x42, 0x03, 0x00,
            0x61, 0x23, 0x01, 0x5A, 0x03, 0x0E, 0x00,
            0x62, 0x56, 0x00, 0x5E, 0x29, 0x00,
            0x4D, 0x03, 0x1A, 0x5C, 0x02, 0x15, 0x00,
            0x4F, 0x04, 0x07, 0x60, 0x01, 0x16, 0x00,
            0x64, 0x02, 0x00,
        };
        const auto decoded = decode_heap_tfx(program);
        const std::vector<uint8_t> values{0x42, 0x03, 0x63, 0x02};
        CHECK(decoded.values == values);
        CHECK(decoded.writes.size() == 4);
        if (decoded.writes.size() == 4) {
            const auto& texture = decoded.writes[0];
            CHECK(texture.kind == TfxHeapKind::Texture && texture.index == 0x123 && texture.reg == 0x0E);
            CHECK(!texture.external && texture.view_type == 3);
            const auto& sampler = decoded.writes[1];
            CHECK(sampler.kind == TfxHeapKind::Sampler && sampler.index == 0x56 && sampler.reg == 0x29);
            const auto& external = decoded.writes[2];
            CHECK(external.external && external.extern_id == 3 && external.offset == 0x1A && external.reg == 0x15);
            CHECK(decoded.writes[3].kind == TfxHeapKind::Uav && decoded.writes[3].external);
        }
        const std::vector<uint8_t> sequencer{0x42, 0, 0, 0x4C, 0};
        const std::vector<uint8_t> sequencer_values{0x42, 0, 0x4C, 0};
        CHECK(decode_heap_tfx(sequencer, true).values == sequencer_values);
        const std::vector<uint8_t> atlas{0x69, 0x09, 0, 0x11, 0x6A, 0x0B, 0, 0, 0x53, 0xD0};
        const std::vector<uint8_t> atlas_values{0x68, 0x09, 0x11, 0x69, 0x0B, 0, 0x53, 0xD0};
        const std::vector<uint8_t> atlas_resources{9, 11};
        const auto decoded_atlas = decode_heap_tfx(atlas);
        CHECK(decoded_atlas.values == atlas_values);
        CHECK(decoded_atlas.atlas_resources == atlas_resources);
        const std::vector<uint8_t> mixed{0x4D, 3, 0x13, 0x67, 0x4D, 3, 0x13, 0x59, 0x0A};
        const auto legacy = inspect_tfx_bindings(decode_heap_tfx(mixed).values);
        CHECK(legacy.extern_textures.size() == 1 && legacy.extern_textures.front().slot == 0x0A);
        bool rejected = false;
        try {
            decode_heap_tfx(std::span(program).subspan(3, 6));
        } catch (const std::runtime_error&) {
            rejected = true;
        }
        CHECK(rejected);
    }

    // A room takes precedence over its encompassing region, including with a rotated placement.
    {
        const std::array regions{
            MapLandmark{.name = 1, .lo = {-30, -30, -20}, .hi = {30, 30, 20},
                        .to_local = {1, 0, 0, 0, 1, 0, 0, 0, 1}, .bounds_volume = 144000},
            MapLandmark{.position = {10, 0, 2}, .name = 2, .lo = {-4, -1, -1}, .hi = {4, 1, 1},
                        .to_local = {0, 1, 0, -1, 0, 0, 0, 0, 1}, .bounds_volume = 32,
                        .hulls = {{{1, 0, 0, -3.5f}}}},
        };
        CHECK(map_landmark_at(regions, {10, 3, 2}) == 2);
        CHECK(map_landmark_at(regions, {10, 3.75f, 2}) == 1);
        CHECK(map_landmark_at(regions, {13, 0, 2}) == 1);
        CHECK(map_landmark_at(regions, {10, 3, 6}) == 1);
        CHECK(map_landmark_at(regions, {50, 0, 0}) == 0);
    }

    // Movie audio channels differ from the 13 localized-text slots.
    {
        using enum TextLanguage;
        constexpr std::pair<uint8_t, TextLanguage> dubbed[] = {
            {1, English}, {2, French}, {3, Italian}, {4, German}, {5, Spanish}, {6, Japanese},
            {7, Portuguese}, {8, SpanishLatAm}, {10, ChineseSimplified}, {11, Russian}, {12, Polish}, {13, Korean}
        };
        MovieEntry movie;
        movie.info.audio.push_back({0, 2, 44100, 1, 44100});
        for (const auto& [channel, language] : dubbed)
            movie.info.audio.push_back({channel, 2, 48000, 6, 480000});
        for (const auto* filename : {"nux_intro.usm", "zone_select_takeover.usm"}) {
            movie.info.filename = filename;
            for (const auto& [channel, language] : dubbed) {
                CHECK(movie_audio_language(movie, channel) == language);
                CHECK(default_movie_audio_channel(movie, language) == channel);
            }
            CHECK(movie_audio_is_placeholder(movie, movie.info.audio.front()));
            CHECK(!movie_audio_language(movie, 9));
            CHECK(default_movie_audio_channel(movie, ChineseTraditional) == 10);
        }
        movie.info.audio.erase(movie.info.audio.begin() + 2);  // French missing
        CHECK(default_movie_audio_channel(movie, French) == 1);
        movie.info.filename = "unverified.usm";
        CHECK(!movie_audio_language(movie, 6));
        CHECK(!movie_audio_is_placeholder(movie, movie.info.audio.front()));
        CHECK(default_movie_audio_channel(movie, Japanese) == 0);
    }

    // A brief loud ambient mechanical burst must be reduced, even in a long quiet bed.
    {
        PcmAudio pcm{100, 2, std::vector<int16_t>(200)};
        for (size_t frame = 20; frame < 30; ++frame) pcm.samples[frame * 2 + 1] = -32768;
        const PcmLevel level = measure_pcm_level(pcm);
        CHECK(level.peak == 1.0f && level.short_rms == 1.0f);
        CHECK(std::abs(limit_ambient_gain(0.75f, level) - 0.0631f) < 1e-5f);
        CHECK(limit_ambient_gain(0.01f, level) == 0.01f);
        CHECK(limit_ambient_gain(0.5f, {}) == 0.5f);
    }
    // TagHash seen in w64_sr_globals_0120: 0x80A51CAA -> pkg 0x128, entry 0x1CAA
    TagHash h(0x80A51CAA);
    CHECK(h.is_pkg_ref());
    CHECK(h.pkg_id() == 0x128);
    CHECK(h.entry_index() == 0x1CAA);
    CHECK(TagHash::make(0x128, 0x1CAA) == h);
    CHECK(TagHash().is_none());

    std::vector<uint8_t> buf = {0x35, 0x00, 0x02, 0x00, 0x78, 0x56, 0x34, 0x12, 'h', 'i', 0};
    BinaryReader r(buf);
    CHECK(r.u16_at(0) == 0x35);
    CHECK(r.u16_at(2) == 2);
    CHECK(r.u32_at(4) == 0x12345678);
    CHECK(r.cstr_at(8) == "hi");
    bool threw = false;
    try { r.u64_at(8); } catch (const std::out_of_range&) { threw = true; }
    CHECK(threw);

    // Vec layout taken from string container 80A40282: count at 0x08, rel offset at 0x10 -> header at 0x60.
    std::vector<uint8_t> tag(0x80, 0);
    auto put32 = [&](size_t o, uint32_t v) { std::memcpy(tag.data() + o, &v, 4); };
    auto put64 = [&](size_t o, uint64_t v) { std::memcpy(tag.data() + o, &v, 8); };
    put64(0x08, 2);
    put64(0x10, 0x50);
    put64(0x60, 2);
    put32(0x68, 0x80800070);
    put32(0x70, 0xAAAA);
    put32(0x74, 0xBBBB);
    TagReader tr(tag);
    auto v = tr.vec_at(0x08);
    CHECK(v.count == 2);
    CHECK(v.data == 0x70);
    CHECK(v.element_class == 0x80800070);
    CHECK(tr.u32_at(v.data + 4) == 0xBBBB);
    const auto typed = tr.typed_vec_at(0x08, 0x80800070, 4);
    CHECK(typed && typed->data == v.data && typed->count == v.count);
    CHECK(!tr.typed_vec_at(0x08, 0x80800070, 16));
    CHECK(!tr.typed_vec_at(0x08, 0x80800071, 4));
    CHECK(!tr.typed_vec_at(0x78, 0x80800070, 4));
    put64(0x60, 3);  // header count mismatch must be rejected
    CHECK(!tr.typed_vec_at(0x08, 0x80800070, 4));
    threw = false;
    try { tr.vec_at(0x08); } catch (const std::runtime_error&) { threw = true; }
    CHECK(threw);

    {
        std::vector<uint8_t> dxbc(52);
        std::memcpy(dxbc.data(), "DXBC", 4);
        dxbc[28] = 1;
        dxbc[32] = 36;
        std::memcpy(dxbc.data() + 36, "SFI0", 4);
        dxbc[40] = 8;
        CHECK(!shader_uses_direct_heap(dxbc));
        dxbc[47] = 2;
        CHECK(shader_uses_direct_heap(dxbc));
        dxbc[47] = 4;
        CHECK(shader_uses_direct_heap(dxbc));
    }

    // TFX VM: operand order (a - b with b on top), outputs, temps, permute, cubic.
    {
        const float4 k[] = {{1, 2, 3, 4}, {10, 20, 30, 40}, {2, 0, 0, 1}, {3, -4, 0, 0}};
        std::vector<float4> out(8);
        const uint8_t bc[] = {
            0x42, 0x01, 0x42, 0x00, 0x02, 0x53, 0x00,  // out0 = k1 - k0
            0x42, 0x00, 0x29, 0xE4, 0x53, 0x01,        // out1 = k0.wzyx (selectors 11 10 01 00)
            0x42, 0x00, 0x58, 0x03, 0x57, 0x03, 0x42, 0x01, 0x03, 0x53, 0x02,  // temp3 = k0; out2 = temp3 * k1
            0x42, 0x00, 0x42, 0x02, 0x0F, 0x53, 0x03,  // out3 = cubic(x=k0, c=k2)
            0x42, 0x03, 0x2D, 0x53, 0x04,              // out4 = broadcast length(k3)
            0x80, 0x42, 0x00, 0x53, 0x05,              // return stops execution
        };
        auto res = run_tfx(bc, k, out);
        CHECK(res.unsupported.empty());
        CHECK((out[0] == float4{9, 18, 27, 36}));
        CHECK((out[1] == float4{4, 3, 2, 1}));
        CHECK((out[2] == float4{10, 40, 90, 160}));
        CHECK((out[3] == float4{3, 17, 55, 129}));
        CHECK((out[4] == float4{5, 5, 5, 5}));
        CHECK((out[5] == float4{0, 0, 0, 0}));
    }

    // Sequencer (map environment channel expressions): 0x4A n pushes input n, 0x49 is the
    // eight-stop gradient, 0x4C n pops to output n.
    {
        float4 k[11]{};
        k[1] = {1, 0, 0, 0};           // red delta at stop 0
        k[5] = {0, 0, 0, 2};           // red delta at stop 7
        k[9] = {0.2f, 0.4f, 0.6f, 0.7f};
        k[10] = {0.8f, 0.9f, 0.95f, 0.97f};
        const uint8_t bc[] = {0x4A, 0x00, 0x29, 0x00, 0x49, 0x00, 0x4C, 0x01};
        auto at = [&](float t) {
            std::vector<float4> out(2);
            TfxEnvironment env;
            env.sequencer_input = [t](uint8_t i) { return i == 0 ? float4{t, 0, 0, 0} : float4{}; };
            run_tfx(bc, k, out, env);
            return out[1][0];
        };
        CHECK(std::fabs(at(0.3f) - 0.5f) < 1e-5f);    // half way through segment 0
        CHECK(std::fabs(at(0.985f) - 2.0f) < 1e-4f);  // segment 0 full, half way through 7 (ends at 1)
        CHECK(at(0.1f) == 0);
    }

    // Material frame evaluation: time-driven UVs, edited object state, real global defaults and
    // an output that reads its initial value. Rewinding must reproduce the original frame.
    {
        const float4 initial[] = {{5, 5, 5, 5}, {7, 8, 9, 10}, {0, 0, 0, 0}, {0, 0, 0, 0}};
        const float4 constants[] = {{0.04f, 0.04f, 0.04f, 0.04f}};
        const uint8_t program[] = {
            0x51, 0x00, 0x4A, 0x01, 0x00, 0x01, 0x53, 0x00, // initial[0] + frame.time
            0x4A, 0x01, 0x00, 0x42, 0x00, 0x03, 0x1D, 0x53, 0x02, // frac(time * .04)
            0x62, 0xEA, 0xA8, 0xE3, 0xCF, 0x63, 0xCA, 0x03, 0x53, 0x03,
        };
        float time = 0, gate = 1;
        TfxEnvironment env;
        env.extern_float = [&](uint8_t id, uint8_t off) { return id == 1 && off == 0 ? time : 0; };
        env.object_channel = [&](uint32_t h) { CHECK(h == 0xEAA8E3CF); return float4{gate, gate, gate, gate}; };
        env.global_channel = [&](uint8_t ch) { CHECK(ch == 202); return float4{0, 16, 16, 0.5f}; };
        std::vector<float4> out;
        const auto result = evaluate_tfx(program, constants, initial, out, env);
        CHECK(result.unsupported.empty());
        CHECK(result.live_inputs);
        CHECK(out[0] == initial[0]);
        CHECK(out[1] == initial[1]);
        CHECK((out[3] == float4{0, 16, 16, 0.5f}));
        const auto first = out;
        time = 2.5f;
        gate = 0;
        evaluate_tfx(program, constants, initial, out, env);
        CHECK((out[0] == float4{7.5f, 7.5f, 7.5f, 7.5f}));
        CHECK(std::fabs(out[2][0] - 0.1f) < 1e-6f);
        CHECK(out[1] == initial[1]);
        CHECK((out[3] == float4{}));
        time = 0;
        gate = 1;
        evaluate_tfx(program, constants, initial, out, env);
        CHECK(out == first);
        const uint8_t globals_only[] = {0x63, 0xCA, 0x53, 0x00};
        CHECK(!evaluate_tfx(globals_only, {}, initial, out, env).live_inputs);
    }

    {
        const uint8_t atlas[] = {0x68, 0, 0xBB, 0x53, 0, 0x69, 4, 0, 0x53, 1, 0x68, 5, 0x11, 0x53, 2};
        const auto sky_atlas = tfx_animated_atlas_operands(atlas);
        CHECK(sky_atlas.size() == 1 && sky_atlas.front().count == 4);
        CHECK(tfx_animated_atlas_operands(std::span(atlas).first(10)).empty());
        const uint8_t object_atlas[] = {0x68, 3, 0x11, 0x68, 4, 0xBB, 0x62, 0xF2, 0x17, 0x53, 0xD4,
                                        0x29, 0x00, 0x69, 5, 0x00};
        const auto material = tfx_animated_atlas_operands(object_atlas);
        CHECK(material.size() == 1 && material.front().count == 5);
        CHECK(tfx_animated_atlas_operands(std::span(object_atlas).subspan(3)).empty());
        const uint8_t dual_atlas[] = {0x68, 0, 0xBB, 0x69, 4, 0, 0x68, 5, 0x11,
                                       0x68, 6, 0x11, 0x68, 7, 0xBB, 0x69, 8, 0};
        const auto dual = tfx_animated_atlas_operands(dual_atlas);
        CHECK(dual.size() == 2 && dual[0].step == 0 && dual[0].count == 4 && dual[0].scale == 5);
        CHECK(dual.size() == 2 && dual[1].step == 7 && dual[1].count == 8 && dual[1].scale == 6);
        const uint8_t layers[] = {0x68, 0, 0xBB, 0x68, 1, 0xBB, 0x68, 2, 0xBB,
                                  0x69, 5, 0, 0x69, 6, 0, 0x69, 7, 0,
                                  0x68, 8, 0x11, 0x68, 9, 0x11, 0x68, 10, 0x11};
        const auto mapped = tfx_animated_atlas_operands(layers);
        CHECK(mapped.size() == 3 && mapped[2].step == 2 && mapped[2].count == 7 && mapped[2].scale == 10);
        std::vector<uint8_t> shared{0x68, 3, 0x11, 0x68, 4, 0x11};
        for (uint8_t scale = 5; scale <= 29; scale += 3)
            shared.insert(shared.end(), {0x68, scale, 0x11, 0x68, uint8_t(scale + 1), 0xBB, 0x69, uint8_t(scale + 2), 0});
        const auto shared_slots = tfx_animated_atlas_operands(shared);
        const uint8_t expected_slots[]{1, 2, 1, 1, 1, 2, 2, 2, 1, 2, 2};
        CHECK(shared_slots.size() == std::size(expected_slots));
        for (size_t i = 0; i < shared_slots.size() && i < std::size(expected_slots); ++i)
            CHECK(shared_slots[i].texture_slot == expected_slots[i]);
        CHECK(shared_slots.size() == 11 && shared_slots[0].count == AtlasOperands::kUnspecified &&
              shared_slots[8].count == 25 && shared_slots[10].count == 31);
        TfxEnvironment env;
        env.texture_layer_count = [](uint8_t) { return float4{0.125f, 0.25f, 0.125f, 0.03125f}; };
        env.atlas_frame_count = [](uint8_t operand, uint8_t texture) {
            CHECK(operand == 4 && texture == 0);
            return 32.0f;
        };
        std::array<float4, 3> out{};
        run_tfx(atlas, {}, out, env);
        CHECK((out[0] == float4{0.125f, 0.03125f, 0.125f, 0.03125f}));
        CHECK((out[1] == float4{32, 32, 32, 32}));
        CHECK((out[2] == float4{0.125f, 0.25f, 0.125f, 0.25f}));
    }

    {
        // Weather: a state's channels at the middle of their range; unregistered channels skipped.
        WeatherController c;
        c.name = "exp_outpost/hz_emberwave";
        c.states = {{1, {{0x798A4399, 19, 0, 0}, {0xB, 17, 0, 0}}}, {2, {{0x798A4399, 19, 1, 1}, {0xB, 17, 1, 1}, {0xC, -1, 5, 5}}}};
        CHECK(c.heat_cascade());
        c.name = "stripped-name";
        CHECK(c.heat_cascade());
        WeatherController unrelated;
        unrelated.name = "emberwave-but-no-heat-channel";
        unrelated.states = {{1, {{0xB60A35EC, 44, 1, 1}}}};
        CHECK(!unrelated.heat_cascade());
        CHECK(c.strongest_state() == &c.states[1]);
        WeatherState rain{3, {{0xD, 7, 50, 100}}};
        const auto v = weather_values(rain);
        CHECK(v.size() == 1 && v[0].first == 7 && v[0].second == 75);
        CHECK(weather_values(c.states[1]).size() == 2);
    }

    {
        // Atmosphere: lookup slice coordinates between time keys, sun path interpolation.
        MapAtmosphere a;
        for (size_t i = 0; i < 16; ++i) a.slice_times[i] = 0.1f + 0.05f * float(i);
        CHECK(std::fabs(a.slice_coordinate(0.0f) - 0.5f / 16) < 1e-6f);
        CHECK(std::fabs(a.slice_coordinate(0.125f) - 1.0f / 16) < 1e-5f);  // half way from key 0 to key 1
        CHECK(std::fabs(a.slice_coordinate(0.99f) - 15.5f / 16) < 1e-6f);
        a.paths[0] = {{1, 0, 0}, {0, 1, 0}};
        const auto d = a.path_direction(0, 0.25f);  // half way between the two entries
        CHECK(std::fabs(d[0] - d[1]) < 1e-6f && std::fabs(d[0] * d[0] + d[1] * d[1] - 1) < 1e-5f);
        CHECK(a.path_direction(1, 0.5f)[2] == 1);  // an empty path points up
    }

    {
        // A ground-level IK target (the robots' feet, 3.82): thigh and knee turn so the ankle reaches
        // the target node's translation; the limb keeps its lengths and the knee its bend side.
        Skeleton leg;
        leg.parents = {-1, 0, 1, 2, 3};
        leg.hashes = {1, 2, 3, 4, 5};
        leg.bind.resize(5);
        leg.bind[1].translation = {0, 0, 1};
        leg.bind[2].translation = {0, 0.1f, 1};
        leg.bind[3].translation = {0.05f, 0.1f, 0.55f};
        leg.bind[4].translation = {0, 0.1f, 0.1f};
        leg.local_bind.resize(5);
        for (size_t i = 0; i < 5; ++i)
            leg.local_bind[i] = leg.parents[i] < 0 ? leg.bind[i] : inverse(leg.bind[size_t(leg.parents[i])]) * leg.bind[i];
        AnimationRig rig;
        rig.skeleton_bone = {0, 2, 3, 4};
        rig.object_space = {0, 1, 1, 1};
        rig.default_pose.resize(4);
        rig.default_pose[3].translation = {0, 0.1f, 0.1f};
        rig.ik_root = {-1, -1, -1, 2};
        AnimationClip clip;
        clip.frame_count = 1;
        clip.translations = {{3, {{0.12f, 0.1f, 0.12f}}}};
        std::vector<BoneTransform> posed;
        pose_skeleton(leg, rig, clip, 0, posed);
        auto dist = [](const std::array<float, 3>& a, const std::array<float, 3>& b) {
            return std::hypot(a[0] - b[0], a[1] - b[1], a[2] - b[2]);
        };
        CHECK(dist(posed[4].translation, {0.12f, 0.1f, 0.12f}) < 1e-3f);
        CHECK(std::fabs(dist(posed[2].translation, posed[3].translation) - dist(leg.bind[2].translation, leg.bind[3].translation)) < 1e-3f);
        CHECK(std::fabs(dist(posed[3].translation, posed[4].translation) - dist(leg.bind[3].translation, leg.bind[4].translation)) < 1e-3f);
        // Still bent forward: the knee is in front of the hip-ankle line.
        CHECK(posed[3].translation[0] > 0.12f * (1 - posed[3].translation[2]) / 0.88f + 0.02f);
        CHECK(std::fabs(posed[4].rotation[3]) > 0.9999f);  // the ankle keeps its own object rotation
        clip.translations = {{3, {{0.6f, 0.1f, 0.1f}}}};  // far from the FK ankle: not a target
        pose_skeleton(leg, rig, clip, 0, posed);
        CHECK(dist(posed[4].translation, leg.bind[4].translation) < 1e-4f);
    }

    {
        // Clips of a rig family rebind by bone group (3.83): the shared first group keeps its nodes,
        // a group the target rig also has moves to its position there, others are dropped.
        AnimationRig rig;
        rig.skeleton_bone = {0, 1, 2, 3, 4};
        rig.bone_groups = {{0xA, 2}, {0xD, 1}, {0xB, 2}};
        AnimationClip clip;
        clip.bone_count = 5;
        clip.bone_groups = {{0xA, 2}, {0xC, 1}, {0xB, 2}};
        clip.rotations = {{0, {{0, 0, 0, 1}}}, {1, {{0, 0, 0, 1}}}, {2, {{0, 0, 0, 1}}}, {3, {{0, 0, 0, 1}}}, {4, {{0, 0, 0, 1}}}};
        clip.translations = {{2, {{1, 2, 3}}}, {4, {{4, 5, 6}}}};
        const auto mapped = map_clip_groups(clip, rig);
        CHECK(mapped && mapped->bone_count == 5 && mapped->rotations.size() == 4);
        CHECK(mapped->rotations[0].bone == 0 && mapped->rotations[1].bone == 1 && mapped->rotations[2].bone == 3 && mapped->rotations[3].bone == 4);
        CHECK(mapped->translations.size() == 1 && mapped->translations[0].bone == 4 && mapped->translations[0].frames[0][0] == 4);
        clip.bone_groups = {{0xE, 2}, {0xC, 1}, {0xB, 2}};  // the first group is not the rig's
        CHECK(!map_clip_groups(clip, rig));
        clip.bone_groups = {{0xA, 2}};  // groups that do not cover the tracks
        CHECK(!map_clip_groups(clip, rig));
    }

    {
        // A 15 cm prop must preserve engraved text. A moving bone can leave
        // the original box by hundreds of metres without clamping its vertices.
        const std::array<float, 3> center{1, 2, 3}, half{0.1f, 0.1f, 0.15f};
        const float rest = preview_skin_range(center, half);
        CHECK(rest / 1048576.f < 0.00001f);
        BoneTransform moved;
        moved.translation = {315, -8, 11};
        moved.rotation = {0, 0, 1, 0};
        moved.scale = 2;
        const float range = preview_skin_range(center, half, std::span(&moved, 1));
        for (unsigned mask = 0; mask < 8; ++mask) {
            auto corner = center;
            for (int k = 0; k < 3; ++k) corner[k] += (mask & (1u << k)) ? half[k] : -half[k];
            auto p = transform_point(moved, corner);
            for (int k = 0; k < 3; ++k) CHECK(std::abs(p[k] - center[k]) < range);
        }
        CHECK(preview_skin_range(center, half) == rest);
    }
    {
        // A local mechanical joint slides and scales. Its child follows the resulting transform.
        Skeleton mechanism;
        mechanism.parents = {-1, 0, 1};
        mechanism.hashes = {1, 2, 3};
        mechanism.bind.resize(3);
        mechanism.bind[1].translation = {0, 0, 1};
        mechanism.bind[2].translation = {0, 0, 2};
        mechanism.local_bind = mechanism.bind;
        mechanism.local_bind[2].translation = {0, 0, 1};
        AnimationRig rig;
        rig.skeleton_bone = {0, 1};
        rig.object_space = {0, 0};
        rig.default_pose.assign(mechanism.local_bind.begin(), mechanism.local_bind.begin() + 2);
        AnimationClip clip;
        clip.frame_count = 2;
        clip.translations = {{1, {{0, 0, 1}, {0, 0, 2}}}};
        clip.scales = {{1, {1, 2}}};
        std::vector<BoneTransform> posed;
        pose_skeleton(mechanism, rig, clip, 1, posed);
        CHECK(posed[1].translation[2] == 2);
        CHECK(posed[2].translation[2] == 4);
        CHECK(posed[2].scale == 2);
        rig.default_pose[1].translation[2] = 3;
        pose_skeleton(mechanism, rig, clip, 1, posed);
        CHECK(posed[1].translation[2] == 1);
        rig.bind_relative = {0, 1};
        rig.default_pose[1] = {};
        clip.translations[0].frames = {{{0, 0, 0}, {0, 0, 1}}};
        pose_skeleton(mechanism, rig, clip, 0, posed);
        CHECK(posed[1] == mechanism.bind[1]);
        pose_skeleton(mechanism, rig, clip, 1, posed);
        CHECK(posed[1].translation[2] == 2);

        // A matching joint follows by name and bind transform even when the part's bone order differs.
        Skeleton attachment;
        attachment.parents = {-1, 0, 1, 1, -1};
        attachment.hashes = {1, 3, 4, 2, 5};
        attachment.bind.resize(5);
        attachment.bind[1] = mechanism.bind[2];
        CHECK((assembly_pose_map(mechanism, attachment) == std::vector<int32_t>{0, 2, 2, 2, -1}));

        Skeleton variant = mechanism;
        variant.bind[2].translation[2] += 0.1f;
        CHECK((assembly_pose_map(mechanism, variant) == std::vector<int32_t>{0, 1, 2}));
    }

    {
        // Identity-rest finger channels retain the bind axes, and curls use those local axes.
        constexpr float q = 0.70710678f;
        Skeleton hand;
        hand.hashes = {1, 0x67CB838C, 3, 4, 5};
        hand.parents = {-1, 0, 1, 2, 0};
        hand.local_bind.resize(5);
        hand.local_bind[2].rotation = {0, 0, q, q};
        hand.local_bind[3].translation = {0, 1, 0};
        hand.local_bind[4].rotation = hand.local_bind[2].rotation;
        hand.bind = hand.local_bind;
        hand.bind[3] = hand.bind[2] * hand.local_bind[3];

        AnimationRig rig;
        rig.skeleton_bone = {0, 1, 2, 4};
        rig.object_space = {1, 1, 0, 0};
        rig.bind_relative = {0, 0, 1, 0};
        rig.default_pose.resize(rig.size());
        AnimationClip clip;
        clip.frame_count = 2;
        clip.rotations = {{2, {{{0, 0, 0, 1}, {q, 0, 0, q}}}}};

        std::vector<BoneTransform> posed;
        pose_skeleton(hand, rig, clip, 0, posed);
        CHECK(std::fabs(posed[3].translation[0] + 1) < 1e-5f);
        pose_skeleton(hand, rig, clip, 1, posed);
        CHECK(std::fabs(posed[3].translation[2] - 1) < 1e-5f);
        CHECK(posed[1].rotation == BoneTransform{}.rotation);
        CHECK(posed[4].rotation == BoneTransform{}.rotation);
    }

    {
        // The FFT inverse MDCT matches the direct Vorbis formula.
        for (size_t n : {size_t(256), size_t(2048)}) {
            std::vector<float> in(n / 2), fast(n), slow(n);
            for (size_t k = 0; k < in.size(); ++k) in[k] = float(std::sin(double(k) * 0.37) + 0.25 * std::cos(double(k * k) * 0.011));
            inverse_mdct(in, fast);
            double worst = 0;
            for (size_t i = 0; i < n; ++i) {
                double acc = 0;
                for (size_t k = 0; k < n / 2; ++k)
                    acc += in[k] * std::cos(2.0 * 3.14159265358979323846 / double(n) * (double(i) + 0.5 + double(n) / 4) * (double(k) + 0.5));
                worst = std::max(worst, std::abs(acc - double(fast[i])));
            }
            CHECK(worst < 1e-2);
        }
    }

    {
        // ADX: a two-channel stream with one frame of zero samples, then the end marker.
        std::vector<uint8_t> adx = {0x80, 0x00, 0x00, 0x10, 3, 18, 4, 2, 0, 0, 0xBB, 0x80, 0, 0, 0, 32, 0x01, 0xF4, 4, 0};
        adx.resize(0x14, 0);
        for (int ch = 0; ch < 2; ++ch) {
            adx.push_back(0), adx.push_back(9);
            for (int i = 0; i < 16; ++i) adx.push_back(ch ? 0x11 : 0x00);
        }
        adx.push_back(0x80), adx.push_back(0x01);
        adx.resize(adx.size() + 34, 0);
        AdxDecoder dec;
        std::vector<int16_t> pcm;
        dec.feed(std::span(adx).first(10), pcm);  // split mid-header
        dec.feed(std::span(adx).subspan(10), pcm);
        CHECK(dec.sample_rate == 48000 && dec.channels == 2);
        CHECK(pcm.size() == 64);
        CHECK(pcm[0] == 0 && pcm[1] == 10);
        CHECK(dec.ended);

        // @UTF: one per-row u32 column and a constant string column.
        std::vector<uint8_t> t = {'@', 'U', 'T', 'F', 0, 0, 0, 0};
        std::vector<uint8_t> body = {0, 1, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 2, 0, 4, 0, 0, 0, 2};
        body.push_back(0x54), body.insert(body.end(), {0, 0, 0, 6});           // "value", per row, u32
        body.push_back(0x3A), body.insert(body.end(), {0, 0, 0, 12});          // "name", constant string
        body.insert(body.end(), {0, 0, 0, 0});                                // constant -> "abc"
        const uint16_t rows = uint16_t(body.size());
        body.insert(body.end(), {0, 0, 0, 7, 0, 0, 0, 9});
        const uint32_t strings = uint32_t(body.size());
        for (const char* str : {"TBL", "value", "name", "abc"}) body.insert(body.end(), str, str + std::strlen(str) + 1);
        const uint32_t data = uint32_t(body.size());
        auto put32 = [&](size_t o, uint32_t v) { body[o] = uint8_t(v >> 24), body[o + 1] = uint8_t(v >> 16), body[o + 2] = uint8_t(v >> 8), body[o + 3] = uint8_t(v); };
        body[2] = uint8_t(rows >> 8), body[3] = uint8_t(rows);
        put32(4, strings), put32(8, data), put32(12, 0);
        put32(25, 4), put32(30, 10), put32(34, 15);
        t[4] = 0, t[5] = 0, t[6] = uint8_t(body.size() >> 8), t[7] = uint8_t(body.size());
        t.insert(t.end(), body.begin(), body.end());
        auto table = parse_utf_table(t);
        CHECK(table.name == "TBL");
        CHECK(table.rows.size() == 2);
        CHECK(table.integer(1, "value") == 9);
        CHECK(table.text(0, "name") == "abc");
    }

    // UI text: every key has a non-empty text in each interface language, and the
    // languages keep the same printf / std::format placeholders.
    for (size_t i = 0; i < size_t(ui::S::Count); ++i) {
        const auto key = ui::S(i);
        const std::string ja = ui::tr_in(key, ui::Lang::Ja);
        CHECK(!ja.empty());
        CHECK(!std::string(ui::tr_in(key, ui::Lang::En)).empty());
        CHECK(!std::string(ui::tr_in(key, ui::Lang::Ko)).empty());
        auto count = [](const std::string& s, char c) { return std::count(s.begin(), s.end(), c); };
        for (auto l : {ui::Lang::En, ui::Lang::Ko}) {
            const std::string t = ui::tr_in(key, l);
            if (count(t, '{') != count(ja, '{') || count(t, '%') != count(ja, '%')) {
                std::fprintf(stderr, "UI key %zu: placeholders differ in language %d\n", i, int(l));
                ++g_failures;
            }
        }
    }
    CHECK(std::string(ui::tr_in(ui::S::EstimatesHeader, ui::Lang::En)).find("Estimated") != std::string::npos);
    CHECK(std::string(ui::tr_in(ui::S::EstimatesHeader, ui::Lang::Ko)).find("추정") != std::string::npos);
    CHECK(std::string(ui::tr_in(ui::S::EstimatesHeader, ui::Lang::Ja)).find("推定") != std::string::npos);
    CHECK(std::string(ui::trf(ui::S::LogModelLoaded, "m", 2, 1.0, 2.0, "")).size() > 0);
    ui::Lang parsed = ui::Lang::Ja;
    CHECK(ui::parse_lang("ko", parsed) && parsed == ui::Lang::Ko);
    CHECK(!ui::parse_lang("fr", parsed));

    // Codex definition table: one entry with one display component.
    {
        std::vector<uint8_t> b(0x80, 0);
        auto w32 = [&](size_t o, uint32_t v) { std::memcpy(&b[o], &v, 4); };
        auto w64 = [&](size_t o, uint64_t v) { std::memcpy(&b[o], &v, 8); };
        w64(0x00, b.size());
        w64(0x08, 1); w64(0x10, 0x10);                        // Vec -> header at 0x20
        w64(0x20, 1); w32(0x28, nim::kClassCodexDefinition);
        w32(0x30, 0x11111111); w32(0x34, nim::kCodexKindEntry);
        w64(0x38, 1); w64(0x40, 0x10);                        // components -> header at 0x50
        w64(0x50, 1); w32(0x58, 0x808028EB);
        w64(0x60, 0x0C);                                      // pointer -> 0x6C
        w32(0x68, nim::kClassCodexDisplay);
        w32(0x74, 0xCAFEF00D);                                // title hash at +8
        auto defs = nim::parse_codex_definitions(b);
        CHECK(defs.size() == 1);
        CHECK(defs[0].hash == 0x11111111 && defs[0].kind == nim::kCodexKindEntry);
        CHECK(defs[0].components.size() == 1);
        CHECK(defs[0].components[0].cls == nim::kClassCodexDisplay && defs[0].components[0].offset == 0x6C);
        w64(0x60, 0x1000);                                    // pointer out of range
        bool threw = false;
        try { nim::parse_codex_definitions(b); } catch (...) { threw = true; }
        CHECK(threw);
    }

    // AI simulation (3.69): motion choice, patrol inside the firing area, awareness, invisibility.
    {
        nim::MotionSet ms;
        ms.locomotion = {{nim::TagHash(1), 1, 1.2f, {1, 0}}, {nim::TagHash(2), 1, 2.5f, {1, 0}}, {nim::TagHash(3), 1, 1.0f, {-1, 0}}};
        ms.idle = nim::MotionClip{nim::TagHash(4), 3, 0, {}};
        CHECK(!nim::select_motion(ms, {0.1f, 0}).locomotion);
        CHECK(nim::select_motion(ms, {1.2f, 0}).locomotion == size_t(0));
        CHECK(nim::select_motion(ms, {2.6f, 0}).locomotion == size_t(1));
        CHECK(nim::select_motion(ms, {-0.9f, 0}).locomotion == size_t(2));
        CHECK(std::abs(nim::select_motion(ms, {1.8f, 0}).rate - 1.5f) < 0.01f);  // nearest is the 1.2 m/s walk

        nim::MapGameplay g;
        g.scripts.resize(2);
        g.characters.resize(1);
        g.characters[0].name_estimate = "ue_elite_guard";
        nim::MapFiringArea fa;
        fa.outline = {{0, 0, 0}, {10, 0, 0}, {10, 10, 0}, {0, 10, 0}};
        fa.triangles = {{0, 1, 2}, {0, 2, 3}};
        g.firing_areas.push_back(fa);
        g.objectives.push_back({0, {0}});
        nim::MapSquad sq;
        sq.objective = 0;
        sq.members = {0, 0};
        nim::MapGameplayPoint pt;
        pt.position = {5, 5, 0};
        sq.positions = {pt};
        g.squads.push_back(sq);
        auto run = [&](bool invisible, std::array<float, 3> player, float seconds) {
            nim::AiParams prm;
            prm.player_invisible = invisible;
            prm.spawn_range = prm.despawn_range = 1e9f;  // present wherever the player is
            nim::AiSimulation sim(g, prm, 7);
            for (int i = 0; i < int(seconds * 10); ++i) sim.step(0.1f, player);
            return sim.agents();
        };
        const auto a = run(true, {1000, 0, 0}, 60), b = run(true, {1000, 0, 0}, 60);
        CHECK(a.size() == 2 && a[0].sight == 40.0f);
        CHECK(a[0].position == b[0].position && a[1].position == b[1].position);  // deterministic for a seed
        bool inside = true, moved = false;
        for (const auto& x : a) {
            inside = inside && x.position[0] >= -0.01f && x.position[0] <= 10.01f && x.position[1] >= -0.01f && x.position[1] <= 10.01f;
            moved = moved || std::abs(x.position[0] - 5) > 0.5f || std::abs(x.position[1] - 5) > 0.5f;
        }
        CHECK(inside && moved);
        CHECK(a[0].awareness == 0 && a[0].alert == nim::AiAlert::Unaware);
        // An invisible player standing next to them raises no awareness and changes nothing about
        // where they go (3.84).
        const auto c = run(true, {5, 6, 0}, 5), d = run(true, {1000, 0, 0}, 5);
        CHECK(c[0].awareness == 0 && c[0].alert == nim::AiAlert::Unaware && !c[0].sees_player);
        CHECK(c[0].position == d[0].position && c[1].position == d[1].position);
        const auto e = run(false, {5, 6, 0}, 5);
        CHECK(e[0].alert == nim::AiAlert::Alerted);
        CHECK(!nim::ai_estimates(nim::AiParams{}).empty());

        // Spawning by distance (3.111): absent while the player is far, present near, removed
        // again far away, back at the spawn point on return.
        {
            nim::AiSimulation sp(g, nim::AiParams{}, 7);
            for (int i = 0; i < 10; ++i) sp.step(0.1f, {1000, 0, 0});
            CHECK(!sp.agents()[0].active && !sp.agents()[1].active);
            for (int i = 0; i < 100; ++i) sp.step(0.1f, {5, 60, 0});
            CHECK(sp.agents()[0].active && sp.agents()[1].active);
            for (int i = 0; i < 10; ++i) sp.step(0.1f, {1000, 0, 0});
            CHECK(!sp.agents()[0].active && sp.path_stats().despawned == 2);
            sp.step(0.1f, {5, 60, 0});
            // Near its node (the two members share one; the simulation keeps them 0.9 m apart).
            const auto& back = sp.agents()[0];
            CHECK(back.active && std::hypot(back.position[0] - back.home[0], back.position[1] - back.home[1]) < 1.0f);
        }
        // A dropship squad (3.111): the members ride in the bay while the ship arrives, then leave
        // one by one off its rear onto the floor below and patrol.
        {
            nim::MapGameplay gd = g;
            nim::MapSquad ds;
            ds.objective = 0;
            ds.members = {0, 0, 0};
            nim::MapGameplayPoint sp;
            sp.position = {5, 5, 10};
            sp.rotation = {0, 0, 0, 1};
            sp.model = nim::TagHash(0x80ACA5E7u);
            ds.positions = {sp};
            gd.squads = {ds};
            nim::AiSimulation sd(gd, nim::AiParams{}, 7);
            CHECK(sd.dropships().size() == 1 && sd.dropships()[0].members.size() == 3);
            sd.step(0.1f, {1000, 0, 0});
            CHECK(sd.dropship_state(0).phase == nim::AiDropshipPhase::Waiting && !sd.agents()[0].riding);
            sd.call_dropship(0);
            sd.step(0.1f, {1000, 0, 0});
            CHECK(sd.dropship_state(0).phase == nim::AiDropshipPhase::Arriving);
            CHECK(sd.agents()[0].riding && !sd.agents()[0].active && std::abs(sd.agents()[0].position[2] - 12.0f) < 1e-3f);
            float lowest_airborne = 1e9f;
            bool behind = true;
            for (int i = 0; i < 200; ++i) {  // the player near (a far one would see the squad despawn once the ship is gone)
                sd.step(0.1f, {5, 60, 0});
                for (const auto& a : sd.agents())
                    if (a.active && a.exit >= 0) lowest_airborne = std::min(lowest_airborne, a.position[2]), behind = behind && a.position[0] < 2.5f;  // rear of the ship (origin x 5)
            }
            CHECK(lowest_airborne < 0.01f);
            CHECK(behind);
            for (const auto& a : sd.agents()) CHECK(a.active && !a.riding && a.exit < 0 && std::abs(a.position[2]) < 0.01f);

            // The falling agents cross a raised platform before the projected landing on z=0.
            nim::AiSimulation raised(gd, nim::AiParams{}, 7);
            nim::WalkGrid platform;
            platform.x0 = -4.8f;
            platform.y0 = 3;
            platform.cell = 0.1f;
            platform.w = 8;
            platform.h = 40;
            platform.height.assign(platform.w * platform.h, 8.0f);
            platform.set_free(std::vector<uint8_t>(platform.height.size(), 1));
            raised.add_ground_patch(std::move(platform));
            raised.call_dropship(0);
            float lowest = 100;
            for (int i = 0; i < 140; ++i) {
                raised.step(0.1f, {5, 60, 0});
                for (const auto& a : raised.agents())
                    if (a.active) lowest = std::min(lowest, a.position[2]);
            }
            CHECK(std::abs(lowest - 8.0f) < 0.01f);
        }

        // Walk grids (3.72): room to the nearest blocked cell, paths that follow the floor up
        // steps of at most 0.45 m, and bodies kept apart by their radii.
        nim::WalkGrid wg;
        wg.x0 = 0, wg.y0 = 0, wg.cell = 0.25f, wg.w = wg.h = 40;
        wg.height.assign(1600, 0.0f);
        std::vector<uint8_t> free(1600, 1);
        free[20 * 40 + 20] = 0;
        wg.set_free(free);
        CHECK(std::abs(wg.room[20 * 40 + 21] - 0.125f) < 1e-4f && std::abs(wg.room[20 * 40 + 24] - 0.875f) < 1e-4f);
        CHECK(!wg.walkable(5.3f, 5.1f, 0.3f) && wg.walkable(6.2f, 5.1f, 0.5f) && !wg.walkable(6.2f, 5.1f, 0.9f));
        nim::AiParams wide;
        wide.spawn_range = wide.despawn_range = 1e9f;
        nim::AiSimulation ws(g, wide, 7);
        auto stepped = wg;
        for (uint32_t r = 0; r < 40; ++r)
            for (uint32_t c = 30; c < 40; ++c) stepped.height[r * 40 + c] = 1.0f;  // a 1 m ledge from x = 7.5
        ws.set_walk_grid(0, stepped);
        CHECK(ws.path_clear({2, 2, 0}, {7, 2, 0}, 0.3f) && !ws.path_clear({2, 2, 0}, {9, 2, 1}, 0.3f));
        CHECK(ws.ground(8, 2, 0.8f) == 1.0f && ws.ground(8, 2, -1.0f) == std::nullopt);
        ws.set_character_radius(0, 0.6f);
        for (int i = 0; i < 20; ++i) ws.step(0.1f, {1000, 0, 0});
        const auto& sa = ws.agents();
        CHECK(std::hypot(sa[0].position[0] - sa[1].position[0], sa[0].position[1] - sa[1].position[1]) > 1.1f);

        // Path search (3.73): around a wall from y = 0 to 7.5 m at x = 5 m.
        nim::AiSimulation ps(g, nim::AiParams{}, 7);
        auto walled = wg;
        std::vector<uint8_t> open_floor(1600, 1);
        for (uint32_t r = 0; r < 30; ++r) open_floor[r * 40 + 20] = 0;
        walled.set_free(open_floor);
        ps.set_walk_grid(0, walled);
        CHECK(!ps.path_clear({2, 2, 0}, {8, 2, 0}, 0.3f));
        const auto route = ps.find_path({2, 2, 0}, {8, 2, 0}, 0.3f);
        CHECK(route && !route->empty() && route->back() == (std::array<float, 3>{8, 2, 0}));
        if (route) {
            std::array<float, 3> from{2, 2, 0};
            bool walkable = true, around = false;
            for (const auto& w : *route) {
                walkable = walkable && ps.path_clear(from, w, 0.3f);
                around = around || w[1] > 7.5f;
                from = w;
            }
            CHECK(walkable && around);
        }
        CHECK(!ps.find_path({2, 2, 0}, {8, 2, 3}, 0.3f));  // no floor at that height
        CHECK(ps.find_path({2, 2, 0}, {8, 2, 0}, 0.3f) == route);
        auto raised = walled;
        std::ranges::fill(raised.height, 3.0f);
        ps.set_walk_grid(0, std::move(raised));
        CHECK(ps.find_path({2, 2, 3}, {8, 2, 3}, 0.3f).has_value());
        CHECK(!ps.find_path({2, 2, 0}, {8, 2, 0}, 0.3f));
        ps.add_ground_patch(std::move(walled));
        CHECK(ps.find_path({2, 2, 0}, {8, 2, 0}, 0.3f) == route);
    }

    // Material candidates are selected by the most specific matching tag groups.
    {
        DynamicModelMaterials material;
        material.technique_map = {{3, 0, 0}};
        material.techniques = {TagHash(0x80A4BABD), TagHash(0x80A4BAEA), TagHash(0x80A4BACF)};
        material.part_tags = {{{1, 5}}, {{2, 6}}};
        material.technique_conditions = {{}, {0}, {0, 1}};
        const std::pair<uint32_t, uint32_t> base[] = {{1, 7}};
        const std::pair<uint32_t, uint32_t> elite[] = {{1, 5}};
        const std::pair<uint32_t, uint32_t> elite_unit[] = {{1, 5}, {2, 6}};
        CHECK(material.technique(0, 2, base) == TagHash(0x80A4BABD));
        CHECK(material.technique(0, 2, elite) == TagHash(0x80A4BAEA));
        CHECK(material.technique(0, 0, elite_unit) == TagHash(0x80A4BACF));
        CHECK(material.technique(0, 2) == TagHash(0x80A4BACF));
    }
    // Condition rows may cover only the leading ranges; 871AC0EA is "any".
    {
        DynamicModelMaterials material;
        material.technique_map = {{2, 0, 0}, {2, 2, 2}};
        material.techniques = {TagHash(0x80A4A7F2), TagHash(0x80A4A7FB), TagHash(0x80A4A83B), TagHash(0x80A4A844)};
        material.part_tags = {{{1, 5}}, {{1, 0x871AC0EA}}, {{2, 6}, {2, 7}}};
        material.technique_conditions = {{0}, {1}, {1}, {0}};
        const std::pair<uint32_t, uint32_t> named[] = {{1, 5}};
        const std::pair<uint32_t, uint32_t> other[] = {{1, 9}};
        CHECK(material.technique(0, 0, named) == TagHash(0x80A4A7F2));
        CHECK(material.technique(0, 0, other) == TagHash(0x80A4A7FB));
        CHECK(material.technique(1, 0, other) == TagHash(0x80A4A83B));
        // Ranges with the same condition start share the rows (UESC 80B80192 ranges 0 and 1).
        material.technique_map = {{2, 0, 0}, {2, 2, 0}};
        CHECK(material.technique(1, 0, named) == TagHash(0x80A4A83B));
        CHECK(material.technique(1, 0, other) == TagHash(0x80A4A844));
        material.technique_map = {{2, 0, 0}, {2, 2, 2}};
        material.technique_conditions = {{2}, {1}};
        const std::pair<uint32_t, uint32_t> either[] = {{2, 7}, {1, 5}};
        CHECK(material.technique(0, 1, either) == TagHash(0x80A4A7F2));  // 6 or 7
    }

    // Map ambient audio emitter geometry (point, polyline segment, global).
    {
        MapAudioEmitter pt;
        pt.position = {10, 0, 0};
        CHECK(std::abs(pt.distance_to({13, 4, 0}) - 5.0f) < 1e-4f);

        MapAudioEmitter poly;
        poly.polyline = true;
        poly.points = {{0, 0, 0}, {10, 0, 0}, {10, 10, 0}};
        const auto cp = poly.closest_point({5, 3, 0});
        CHECK(std::abs(cp[0] - 5.0f) < 1e-4f && std::abs(cp[1]) < 1e-4f && std::abs(cp[2]) < 1e-4f);
        CHECK(std::abs(poly.distance_to({5, 3, 0}) - 3.0f) < 1e-4f);
        CHECK(std::abs(poly.distance_to({14, 5, 0}) - 4.0f) < 1e-4f);

        MapAudioEmitter glob;
        glob.global = true;
        glob.position = {999, 999, 999};
        CHECK(glob.distance_to({0, 0, 0}) == 0.0f);
    }

    {
        // A synthetic version 150 bank: event -> play action (250 ms delay) -> sequence container
        // (pitch +100) -> sound (-6 dB, streamed source 0x5000).
        std::vector<uint8_t> hirc;
        auto put8 = [](std::vector<uint8_t>& v, uint8_t x) { v.push_back(x); };
        auto put32 = [](std::vector<uint8_t>& v, uint32_t x) { for (int k = 0; k < 4; ++k) v.push_back(uint8_t(x >> (8 * k))); };
        auto putf = [&](std::vector<uint8_t>& v, float f) { uint32_t x; std::memcpy(&x, &f, 4); put32(v, x); };
        auto node_base = [&](std::vector<uint8_t>& v, uint32_t parent, uint8_t prop, float value) {
            put8(v, 0), put8(v, 0), put8(v, 0), put8(v, 0);  // fx, metadata
            put32(v, 0), put32(v, parent), put8(v, 0);       // bus, parent, bits
            put8(v, 1), put8(v, prop), putf(v, value), put8(v, 0);  // props, no ranges
            put8(v, 0);                                      // positioning
            put8(v, 0), put32(v, 0);                         // aux, reflections bus
            for (int k = 0; k < 6; ++k) put8(v, 0);          // advanced settings
            put8(v, 0), put8(v, 0);                          // state chunk
            put8(v, 0), put8(v, 0);                          // RTPCs
        };
        std::vector<std::pair<uint8_t, std::vector<uint8_t>>> objects;
        std::vector<uint8_t> o;
        put32(o, 0x100), put32(o, 0x00040001), put8(o, 2), put32(o, 0x5000), put32(o, 0), put8(o, 0);
        node_base(o, 0x200, 0x00, -6.0f);
        objects.push_back({2, o});
        o.clear();
        put32(o, 0x200);
        node_base(o, 0, 0x01, 100.0f);
        o.push_back(1), o.push_back(0), o.push_back(0), o.push_back(0), o.push_back(0), o.push_back(0);  // loop 1, modifiers
        putf(o, 0), putf(o, 0), putf(o, 0);
        o.push_back(0), o.push_back(0);  // avoid repeat
        put8(o, 0), put8(o, 0), put8(o, 1), put8(o, 0);  // transition, random, sequence, bits
        put32(o, 1), put32(o, 0x100);
        o.push_back(1), o.push_back(0), put32(o, 0x100), put32(o, 50000);
        objects.push_back({5, o});
        o.clear();
        put32(o, 0x300), o.push_back(0x03), o.push_back(0x04), put32(o, 0x200), put8(o, 0);
        put8(o, 1), put8(o, 0x39), put32(o, 250), put8(o, 0);
        put8(o, 4), put32(o, 0), put32(o, 0);
        objects.push_back({3, o});
        o.clear();
        put32(o, 0x400), put8(o, 1), put32(o, 0x300);
        objects.push_back({4, o});
        put32(hirc, uint32_t(objects.size()));
        for (const auto& [type, body] : objects) {
            put8(hirc, type), put32(hirc, uint32_t(body.size()));
            hirc.insert(hirc.end(), body.begin(), body.end());
        }
        std::vector<uint8_t> bank;
        put32(bank, 0x44484B42), put32(bank, 8), put32(bank, 150), put32(bank, 0xABCD);
        put32(bank, 0x43524948), put32(bank, uint32_t(hirc.size()));
        bank.insert(bank.end(), hirc.begin(), hirc.end());
        const auto b = parse_wwise_bank(bank);
        CHECK(b.id == 0xABCD && b.nodes.size() == 2 && b.actions.size() == 1 && b.events.size() == 1);
        WwisePlayState st;
        const auto voices = wwise_play_event(b, 0x400, st);
        CHECK(voices.size() == 1);
        if (voices.size() == 1) {
            CHECK(voices[0].sound == 0x100 && voices[0].source == 0x5000 && voices[0].stream_type == 2);
            CHECK(std::abs(voices[0].delay - 0.25f) < 1e-4f);
            CHECK(std::abs(voices[0].volume_db + 6.0f) < 1e-4f);
            CHECK(std::abs(voices[0].pitch_cents - 100.0f) < 1e-4f);
            CHECK(voices[0].loops == 1 && voices[0].after < 0);
        }
        CHECK(wwise_is_under(b, 0x100, 0x200) && !wwise_is_under(b, 0x200, 0x100));
        bool threw = false;
        try {
            bank[8] = 140;  // another version
            parse_wwise_bank(bank);
        } catch (const std::exception&) {
            threw = true;
        }
        CHECK(threw);

        // Downmix: a first-order ambisonic frame (W, Y, Z, X) to L/R = (W +- Y) / 2.
        PcmAudio amb;
        amb.sample_rate = 48000, amb.channels = 4, amb.samples = {1000, 200, 7, 9};
        const auto st2 = wwise_downmix(amb);
        CHECK(st2.channels == 2 && st2.samples.size() == 2 && st2.samples[0] == 600 && st2.samples[1] == 400);
        PcmAudio three;
        three.sample_rate = 48000, three.channels = 3, three.samples = {30, 60, 90};
        const auto mono = wwise_downmix(three);
        CHECK(mono.channels == 1 && mono.samples.size() == 1 && mono.samples[0] == 60);

        // A linear curve.
        WwiseCurve c;
        c.points = {{0, 1, 4}, {10, 0, 4}};
        CHECK(std::abs(c.eval(5) - 0.5f) < 1e-4f && std::abs(c.eval(-1) - 1) < 1e-4f && std::abs(c.eval(20)) < 1e-4f);
    }

    // Region permutations (docs/PROGRESS.md 3.92), with the UESC assault's part groups.
    {
        constexpr uint32_t region = 0x51E7A18D, perm = 0x4C58EF8F, state = 0x5266EA90;
        constexpr uint32_t body = 0x6DFE676D, shield = 0xF039E932;
        constexpr uint32_t elite = 0x8972D719, miniboss = 0xBA4C51BA, boss = 0x57C84687;
        DynamicModelMaterials labels;
        labels.part_tags = {{}, {{region, body}, {perm, elite}}, {{region, body}, {perm, 0xB45BD4FA}},
                            {{region, body}, {perm, boss}}, {{state, 0x2CA33BDB}}, {{state, 1}}};
        DynamicModel model;
        auto& mesh = model.meshes.emplace_back();
        mesh.part_range.fill(6);
        mesh.part_range[0] = 0;
        for (uint16_t i = 0; i < 6; ++i) {
            auto& p = mesh.parts.emplace_back();
            p.external_identifier = i;
            p.lod_category = 3;
            p.index_count = 3;
        }
        auto selected = preview_regions(labels, model);
        for (size_t i = 0; i < 6; ++i)
            CHECK(part_group_visible(labels.part_tags[i], selected) == (i == 0 || i == 2 || i == 4));
        RegionPermutations elite_assault;
        elite_assault.region_permutation = {{body, elite}, {0x45E82E50, elite}, {0x9D4305AE, elite}, {shield, elite}, {0x78241582, 0x98322C53}};
        const std::vector<std::pair<uint32_t, uint32_t>> wide = {{state, 0xF85655BE}, {region, shield}, {perm, boss}};
        const std::vector<std::pair<uint32_t, uint32_t>> narrow = {{state, 0xF85655BE}, {region, shield}, {perm, miniboss}, {perm, elite}};
        const std::vector<std::pair<uint32_t, uint32_t>> plain_body = {{region, body}};
        const std::vector<std::pair<uint32_t, uint32_t>> unlisted = {{region, 0x0411CDC4}, {perm, boss}};
        CHECK(!part_group_visible(wide, elite_assault));
        CHECK(part_group_visible(narrow, elite_assault));
        CHECK(part_group_visible(plain_body, elite_assault));
        CHECK(part_group_visible(unlisted, elite_assault));
        // State keys: 6A807A1A pairs {..., none} with 7CB23A4E; a character without the tag is `none`.
        constexpr uint32_t helmet_state = 0x6A807A1A, none = 0x2CA33BDB;
        elite_assault.state = {{helmet_state, none}};
        const std::vector<std::pair<uint32_t, uint32_t>> broken = {{helmet_state, 0x7CB23A4E}, {region, 0x9D4305AE}};
        const std::vector<std::pair<uint32_t, uint32_t>> intact = {{helmet_state, 0xD09AD130}, {helmet_state, none}, {region, 0x9D4305AE}};
        CHECK(!part_group_visible(broken, elite_assault));
        CHECK(part_group_visible(intact, elite_assault));
        CHECK(part_group_visible(narrow, elite_assault));  // 5266EA90 lists no `none`: not a state key
        elite_assault.state = {{helmet_state, 0x7CB23A4E}};
        CHECK(part_group_visible(broken, elite_assault));
        CHECK(!part_group_visible(intact, elite_assault));
    }

    // DynamicModelMaterials::technique with 8-byte 80808682 condition rows (count=0 default,
    // count=1 direct part_tags index, count>=2 multi-key).
    {
        constexpr uint32_t kType = 0xB10F785D, kUnit = 0x26170C92;
        constexpr uint32_t kCore = 0xE1C5A72C, kMiniboss = 0x9A3D2CCB, kBoss = 0x5CFE4C22, kElite = 0x574459CE, kBase = 0x4CF9B596;
        constexpr uint32_t kAssault = 0x5DC4DC56;
        DynamicModelMaterials m;
        m.part_tags = {
            {{kType, kCore}},      // 0
            {{kType, kMiniboss}},  // 1
            {{kType, kBoss}},      // 2
            {{kType, kElite}},     // 3
            {{kUnit, kAssault}},   // 4
        };
        m.technique_map = {{6, 0, 0}};
        m.techniques = {TagHash(0x80A4BABD), TagHash(0x80A4BAC6), TagHash(0x80A4BACF),
                        TagHash(0x80A4BAD8), TagHash(0x80A4BAE1), TagHash(0x80A4BAEA)};
        m.technique_conditions = {
            {0, 4},  // core & assault
            {1, 4},  // miniboss & assault
            {2, 4},  // boss & assault
            {3, 4},  // elite & assault
            {1},     // miniboss only (count=1 direct)
            {},      // default (count=0)
        };
        const std::pair<uint32_t, uint32_t> t_miniboss[] = {{kType, kMiniboss}, {kUnit, kAssault}};
        const std::pair<uint32_t, uint32_t> t_boss[] = {{kType, kBoss}, {kUnit, kAssault}};
        const std::pair<uint32_t, uint32_t> t_elite[] = {{kType, kElite}, {kUnit, kAssault}};
        const std::pair<uint32_t, uint32_t> t_base[] = {{kType, kBase}, {kUnit, kAssault}};
        CHECK(m.technique(0, 0, t_miniboss).value == 0x80A4BAC6);
        CHECK(m.technique(0, 0, t_boss).value == 0x80A4BACF);
        CHECK(m.technique(0, 0, t_elite).value == 0x80A4BAD8);
        CHECK(m.technique(0, 0, t_base).value == 0x80A4BAEA);
    }

    // Long- and short-range units respond differently to the same contact, then search and return.
    {
        MapGameplay gp;
        gp.characters.resize(2);
        gp.characters[0].name_estimate = "uesc_sniper";
        gp.characters[1].name_estimate = "uesc_ghost";
        auto& fa = gp.firing_areas.emplace_back();
        fa.outline = {{-30, -30, 0}, {30, -30, 0}, {30, 30, 0}, {-30, 30, 0}};
        fa.triangles = {{0, 1, 2}, {0, 2, 3}};
        gp.objectives.push_back({0, {0}});
        for (size_t i = 0; i < 2; ++i) {
            auto& sq = gp.squads.emplace_back();
            sq.objective = 0;
            sq.members = {i};
            sq.positions.push_back({{0, 0, 0}, {0, 0, 0, 1}});
        }
        AiParams p;
        p.player_invisible = false;
        p.fov_degrees = 360;
        AiSimulation sim(gp, p, 9);
        bool withdrew = false, advanced = false;
        for (int i = 0; i < 50; ++i) {
            sim.step(0.05f, {10, 0, 1.6f});
            withdrew |= sim.agents()[0].action == AiAction::Withdraw;
            advanced |= sim.agents()[1].action == AiAction::Advance;
        }
        CHECK(withdrew && advanced);
        CHECK(sim.agents()[0].position[0] < -0.5f);
        CHECK(sim.agents()[1].position[0] > 0.5f);
        const auto contact = sim.agents()[0].last_seen;
        sim.step(0.1f, {10, 7, 12});
        CHECK(sim.agents()[0].action == AiAction::Investigate);
        CHECK(sim.agents()[0].last_seen == contact);
        bool searched = false, returned = false;
        for (int i = 0; i < 200; ++i) {
            sim.step(0.05f, {10, 7, 12});
            searched |= sim.agents()[1].action == AiAction::Search;
            returned |= sim.agents()[0].action == AiAction::Return;
        }
        CHECK(searched && returned);
        CHECK(sim.agents()[0].last_seen == contact);
    }

    // An occluded member receives the spotter's contact only when it belongs to the squad.
    {
        MapGameplay gp;
        gp.characters.resize(1);
        auto& squad = gp.squads.emplace_back();
        squad.members = {0, 0};
        squad.positions = {{{0, 5, 0}, {0, 0, 0, 1}}, {{0, 0, 0}, {0, 0, 0, 1}}};
        auto& outsider = gp.squads.emplace_back();
        outsider.members = {0};
        outsider.positions = {{{-2, 0, 0}, {0, 0, 0, 1}}};
        AiParams p;
        p.player_invisible = false;
        p.fov_degrees = 360;
        AiSimulation sim(gp, p, 42);
        WalkGrid grid;
        grid.x0 = grid.y0 = -10;
        grid.w = grid.h = 80;
        grid.cell = 0.25f;
        grid.height.assign(6400, 0);
        std::vector<uint8_t> free(6400, 1);
        for (size_t y = 37; y < 44; ++y)
            for (size_t x = 58; x < 62; ++x) {
                grid.height[y * 80 + x] = 3;
                free[y * 80 + x] = 0;
            }
        grid.set_free(free);
        sim.add_ground_patch(std::move(grid));
        for (int i = 0; i < 28; ++i) sim.step(0.05f, {8, 0, 1.6f});
        const auto& agents = sim.agents();
        CHECK(agents[0].alert == AiAlert::Alerted && agents[0].sees_player);
        CHECK(agents[1].alert == AiAlert::Suspicious && !agents[1].sees_player);
        CHECK(agents[1].last_seen == agents[0].last_seen);
        CHECK(agents[2].alert == AiAlert::Unaware && !agents[2].sees_player);
    }

    // AI wall-occluded line of sight and Compiler chamber patrol / alert charge.
    {
        MapGameplay gp;
        auto& ch = gp.characters.emplace_back();
        ch.entity = TagHash(0x80A97147);
        ch.name_estimate = "pfhor_compiler___";
        auto& sq = gp.squads.emplace_back();
        sq.members = {0};
        sq.positions.push_back({{0, 0, 0}, {0, 0, 0, 1}});

        AiParams p;
        p.player_invisible = false;
        AiSimulation sim(gp, p, 42);
        WalkGrid g;
        g.x0 = -10; g.y0 = -10; g.cell = 0.5f; g.w = 40; g.h = 40;
        std::vector<uint8_t> free(size_t(g.w) * g.h, 1);
        g.height.assign(size_t(g.w) * g.h, 0.0f);
        // Place a 3 m tall wall/container at x in [3, 4], y in [-3, 3].
        for (uint32_t y = 14; y <= 26; ++y)
            for (uint32_t x = 26; x <= 28; ++x) {
                free[size_t(y) * g.w + x] = 0;
                g.height[size_t(y) * g.w + x] = 3.0f;
            }
        g.set_free(free);
        sim.add_ground_patch(std::move(g));

        CHECK(!sim.line_of_sight({0, 0, 1.6f}, {6, 0, 1.6f}));  // blocked by 3 m wall
        CHECK(sim.line_of_sight({0, 0, 1.6f}, {0, 6, 1.6f}));   // open floor

        // A stationary player behind the wall is neither seen nor heard.
        for (int k = 0; k < 30; ++k) sim.step(0.1f, {6, 0, 1.6f});
        CHECK(sim.agents()[0].alert == AiAlert::Unaware);
        bool charged = false, surged = false, recovered = false;
        for (int k = 0; k < 65; ++k) {
            sim.step(0.1f, {0, 7, 1.6f});
            const auto& a = sim.agents()[0];
            charged |= a.action == AiAction::Charge && a.compiler_charge > 0.5f && a.velocity == decltype(a.velocity){};
            surged |= a.action == AiAction::Surge && a.compiler_charge > 0.65f && std::hypot(a.velocity[0], a.velocity[1]) > 0.5f;
            recovered |= a.action == AiAction::Recover && a.compiler_charge < 0.5f;
        }
        CHECK(sim.agents().size() == 1 && sim.agents()[0].is_compiler);
        CHECK(charged && surged && recovered);

        AiSimulation hover(gp, p, 42);
        WalkGrid blocked;
        blocked.x0 = blocked.y0 = -5;
        blocked.w = blocked.h = 20;
        blocked.cell = 0.5f;
        blocked.height.assign(400, -2.5f);
        blocked.set_free(std::vector<uint8_t>(400));
        hover.add_ground_patch(std::move(blocked));
        hover.hold_event_squads({0});
        CHECK(hover.release_squad(0) == 1);
        CHECK(hover.agents()[0].active && hover.agents()[0].position == gp.squads[0].positions[0].position);
    }

    if (g_failures) return 1;
    std::puts("all tests passed");
    return 0;
}
