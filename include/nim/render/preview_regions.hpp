#pragma once
#include "nim/content/tfx.hpp"

#include <algorithm>
#include <set>
#include <tuple>

namespace nim {

// Some default rows deliberately contain null techniques. For an unqualified
// preview choose a single authored row, never mix different variants per part.
inline uint32_t preview_material_permutation(const DynamicModelMaterials& m, const std::set<uint16_t>& required) {
    uint32_t selected = m.default_permutation;
    auto coverage = [&](uint32_t row) {
        return std::ranges::count_if(required, [&](uint16_t v) { return !m.technique(v, row).is_none(); });
    };
    auto best = coverage(selected);
    const size_t limit = std::min<size_t>(m.permutation_count, m.techniques.size());
    for (uint32_t row = 0; row < limit && size_t(best) < required.size(); ++row) {
        if (auto n = coverage(row); n > best) {
            best = n;
            selected = row;
        }
    }
    return selected;
}

// A bare model has no spawn state. Group selectors are alternatives even when
// their vertices, materials and render stages differ. Keep common parts and
// choose one coherent permutation for related regions (e.g. body and helmet).
inline RegionPermutations preview_regions(const DynamicModelMaterials& materials, const DynamicModel& model) {
    constexpr uint32_t region = 0x51E7A18D, permutation = 0x4C58EF8F;
    constexpr uint32_t standard = 0xB45BD4FA, default_name = 0x2EA8FB98, none = 0x2CA33BDB;
    RegionPermutations out;
    std::set<unsigned> active;
    for (const auto& mesh : model.meshes)
        for (unsigned stage : {0u, 2u, 8u, 9u})
            for (size_t i = mesh.part_range[stage]; i < mesh.part_range[stage+1] && i < mesh.parts.size(); ++i)
                if (mesh.parts[i].index_count && (mesh.parts[i].lod_category & 1))
                    active.insert(mesh.parts[i].external_identifier);

    std::map<uint32_t, std::vector<uint32_t>> choices;
    std::map<uint32_t, std::set<uint32_t>> coverage;
    std::set<uint32_t> states;
    for (auto id : active) {
        if (id >= materials.part_tags.size()) continue;
        const auto& tags = materials.part_tags[id];
        for (auto [key, value] : tags) {
            if (key != region && key != permutation && value == none) states.insert(key);
            if (key != region) continue;
            for (auto [k, p] : tags) {
                if (k != permutation) continue;
                coverage[p].insert(value);
                choices[value].push_back(p);
            }
        }
    }
    for (auto key : states) out.state.emplace_back(key, none);
    for (const auto& [r, options] : choices) {
        const auto score = [&](uint32_t p) {
            return std::tuple{p == standard, p == default_name, coverage.at(p).size(), std::ranges::count(options, p)};
        };
        // A tie retains the first authored option, including across duplicated tags.
        out.region_permutation.emplace_back(r, *std::ranges::max_element(options, {}, score));
    }
    return out;
}

} // namespace nim
