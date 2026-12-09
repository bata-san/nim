#pragma once

#include "nim/content/tfx.hpp"

namespace nim {

// Asset exceptions verified against the package layouts before and after 2026-12-09.
// Some old numeric tags are valid entries in the revised build, but point to other assets.
struct AssetTag {
    uint32_t legacy, revised;
    TagHash in(PackageManager& pm) const {
        return TagHash(uses_direct_tfx(pm) ? revised : legacy);
    }
    bool matches(TagHash tag) const { return !tag.is_none() && (tag.value == legacy || tag.value == revised); }
};

inline constexpr AssetTag kUescDropshipModel{0x80ACA5E7, 0x80A5E04F};
inline constexpr AssetTag kFlyoverModel{0x80B580E0, 0x80B445F0};
inline constexpr AssetTag kCompilerEntity{0x80A97147, 0x80AB1C39};
inline constexpr AssetTag kCompilerIdle{0x80A97148, 0x80A62AA9};
inline constexpr AssetTag kCompilerModel{0x80A9707E, 0x80A628E5};
inline constexpr AssetTag kCompilerRig{0x80B80983, 0x80A62971};

inline bool is_dropship_spawner(PackageManager& pm, TagHash tag) {
    return tag == AssetTag{0x80ACA699, 0x80A5E0FD}.in(pm) ||
           tag == AssetTag{0x80ACA69F, 0x80A5E0F6}.in(pm) ||
           tag == AssetTag{0x80ACA6A4, 0x80A5E0EE}.in(pm);
}

inline bool is_lockdown_ship(PackageManager& pm, TagHash tag) {
    return tag == AssetTag{0x80B08991, 0x80B394F2}.in(pm) || tag == AssetTag{0x80B0D412, 0x80B455D1}.in(pm);
}

inline bool is_flyover_ship(PackageManager& pm, TagHash tag) {
    return tag == AssetTag{0x80B580F3, 0x80B44602}.in(pm) || tag == AssetTag{0x80B580F9, 0x80B44608}.in(pm);
}

} // namespace nim
