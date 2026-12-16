#pragma once
#include "nim/content/animation.hpp"

#include <algorithm>
#include <cmath>

namespace nim {

// Packed positions use signed 21/21/22 bits. A 2048 m half-range merges
// lettering less than 1.95 mm apart. Enclose the transformed bind box instead.
// A weighted average of its transformed vertices stays within this bound.
inline float preview_skin_range(std::array<float, 3> center, std::array<float, 3> half,
                                std::span<const BoneTransform> bones = {}) {
    const float radius = std::hypot(half[0], half[1], half[2]);
    float bound = std::max(0.5f, radius);
    for (const auto& bone : bones) {
        const auto p = transform_point(bone, center);
        for (size_t i = 0; i < 3; ++i)
            bound = std::max(bound, std::abs(p[i] - center[i]) + std::abs(bone.scale) * radius);
    }
    // Stable quantization across neighboring frames. Include one positive endpoint step.
    return std::exp2(std::ceil(std::log2(bound * 1.00001f)));
}

} // namespace nim
