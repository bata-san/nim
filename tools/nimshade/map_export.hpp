// Whole-map FBX export (tools/fbx/map_export.py, PROGRESS 3.143): the geometry dump and the
// texture-space bake hooks nimshade runs inside its map path.
#pragma once
#include "nim/content/map.hpp"
#include "nim/render/scene.hpp"
#include <filesystem>
#include <map>
#include <optional>
#include <span>
#include <vector>

namespace nim::map_export {

// One prepared map mesh: a terrain patch (identity placement) or a placed static / entity model.
struct Source {
    char kind = 's';  // 't' terrain, 's' static mesh, 'e' entity model
    const PreparedMesh* mesh = nullptr;
    std::span<const std::array<float, 12>> rows;
};

// The opaque G-buffer groups an export bakes: stage 0 at the highest detail (LOD bit 0).
bool exported_group(const PreparedMesh::Group& g);

// Writes <dir>/manifest.json and <dir>/geo/<job>.bin (object-space vertices, triangles and the
// SV_PrimitiveID -> triangle table of every exported group).
void dump(const std::filesystem::path& dir, std::span<const std::optional<PreparedMesh>> prepared, std::span<const Source> sources,
          const std::vector<std::vector<InputElement>>& layouts);

// The bake geometry shaders of one atlas page: <page>/<job>_<group>_<chunk>.gs.dxil.
class Bake {
public:
    explicit Bake(const std::filesystem::path& page);
    // Replaces the mesh's groups by one copy of each exported group per chunk shader. False: the
    // mesh has nothing on this page (leave it out).
    bool apply(PreparedMesh& mesh, size_t job) const;
    size_t meshes() const { return files_.size(); }
    bool has(size_t job) const { return files_.contains(job); }
    // The placement (index into the dump's rows) a job is drawn at.
    size_t row(size_t job) const { const auto it = rows_.find(job); return it == rows_.end() ? 0 : it->second; }

private:
    std::map<size_t, std::vector<std::tuple<size_t, size_t, std::filesystem::path>>> files_;
    std::map<size_t, std::string> tags_;
    std::map<size_t, size_t> rows_;
};

}  // namespace nim::map_export
