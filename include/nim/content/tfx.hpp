#pragma once
#include "nim/core/package_manager.hpp"
#include "nim/core/tag_hash.hpp"
#include "nim/content/tfx_vm.hpp"

#include <array>
#include <map>
#include <cstdint>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace nim {

// Tiger "TFX" material / mesh structures, verified against Marathon data
// (layouts are close to Destiny 2's; see docs/ARCHITECTURE.md).
constexpr uint32_t kClassTechnique = 0x808031D8;
constexpr uint32_t kClassStaticMesh = 0x80808635;
constexpr uint32_t kClassStaticMeshData = 0x80808620;
constexpr uint32_t kClassRenderGlobals = 0x8080B61C;
constexpr uint32_t kClassDynamicModel = 0x8080881C;

enum class ShaderStage : uint8_t { Vertex, Hull, Domain, Geometry, Pixel, Compute, Count };

struct TextureBinding {
    uint32_t slot = 0;
    TagHash texture;  // resolved (hash32 or hash64 -> TagHash)
};

struct TechniqueStage {
    TagHash shader;                        // shader header (type 33)
    std::vector<TextureBinding> textures;
    std::vector<uint8_t> bytecode;         // TFX expression bytecode filling the cbuffer
    std::vector<std::array<float, 4>> constants;     // constants the bytecode reads (push_const etc.)
    std::vector<std::array<float, 4>> cbuffer_init;  // initial cbuffer contents the bytecode then patches
    std::vector<TagHash> samplers;
    std::vector<TfxHeapWrite> heap_writes;
    std::vector<uint8_t> atlas_resources;
    std::vector<TagHash> heap_resources;
    bool direct = false;
    int32_t cbuffer_slot = -1;
    TagHash cbuffer;
};

struct Technique {
    TagHash tag;
    uint32_t bind_mode = 0;  // 1 = VS+PS, 2 = VS only, 6 = CS ...
    uint64_t used_scopes = 0;
    // Fixed-function state selection (goriath): bytes blend / depth-stencil / rasterizer / depth
    // bias, each an index into the engine's state table with bit 7 = set.
    uint32_t states = 0;
    int blend_state() const { return (states & 0x80) ? int(states & 0x7F) : -1; }
    std::array<TechniqueStage, size_t(ShaderStage::Count)> stages;
    const TechniqueStage& stage(ShaderStage s) const { return stages[size_t(s)]; }
};

std::optional<TagHash> resolve_wide_hash(PackageManager& pm, uint32_t hash32, uint64_t hash64);
Technique load_technique(PackageManager& pm, TagHash tag);
bool uses_direct_tfx(PackageManager& pm);

// DXBC container (DXIL, SM6) for a shader header tag (the type-41 entry whose reference is the header).
std::vector<uint8_t> load_shader_bytecode(PackageManager& pm, TagHash shader_header);

// ---- Static meshes ------------------------------------------------------------------------
struct StaticMeshPart {
    uint32_t index_start = 0, index_count = 0;
    uint8_t buffer_index = 0, lod_category = 0, primitive_type = 0;
};
struct StaticMeshGroup {
    uint16_t part_index = 0;
    uint8_t render_stage = 0;  // 0 = GenerateGbuffer, 4 = ShadowGenerate, 13 = DepthPrepass ...
    uint8_t input_layout = 0;
};
struct StaticMeshBuffers {
    TagHash index, vertex0, vertex1, color;
};
// A static mesh part outside the main groups (SStaticMesh +0x20, Vec<8080861F>, 0x20 bytes):
// the transparent (8) and light shaft occlusion (10) parts, each with its own buffers.
struct StaticMeshSpecialPart {
    uint8_t render_stage = 0;  // +0x00
    uint8_t input_layout = 0;  // +0x01
    uint8_t lod_category = 0;    // +0x02 (bit 0 = highest detail, as StaticMeshPart)
    uint8_t primitive_type = 3;  // +0x03 (3 triangles, 5 strip)
    TagHash index, vertex0, vertex1, color;  // +0x04, +0x08, +0x0C, +0x10
    uint32_t index_start = 0, index_count = 0;  // +0x14, +0x18
    TagHash technique;  // +0x1C
};
struct StaticMesh {
    TagHash tag, data_tag;
    std::vector<StaticMeshSpecialPart> special_parts;
    std::vector<TagHash> techniques;  // one per group
    std::vector<StaticMeshGroup> groups;
    std::vector<StaticMeshPart> parts;
    std::vector<StaticMeshBuffers> buffers;
    std::array<float, 3> mesh_offset{};
    float mesh_scale = 1;
    float texcoord_scale = 1;
    std::array<float, 2> texcoord_offset{};
};
StaticMesh load_static_mesh(PackageManager& pm, TagHash tag);

// ---- Dynamic models (entity meshes: rigid and skinned) -------------------------------------------
// Render stages index the per-mesh part ranges (0 = GenerateGbuffer, 8 = Transparents ...).
constexpr size_t kRenderStageCount = 25;
struct DynamicMeshPart {
    TagHash technique;
    uint16_t variant_shader_index = 0xFFFF;  // into the entity component's technique map
    uint8_t primitive_type = 3;              // 3 triangles, 5 strip
    uint32_t index_start = 0, index_count = 0;
    uint16_t external_identifier = 0;
    uint32_t flags = 0;
    uint16_t lod_role = 0;  // low half of the authored flags at +0x1C
    uint8_t lod_category = 0;                // bit 0 = highest detail
};
struct DynamicMesh {
    TagHash vertex0, vertex1, index, color, skinning;
    // +0x08: float-position meshes (input layout 13, cloth such as the UESC ghost's cape): per
    // vertex four UNORM8 weights, then four skeleton bone indices.
    TagHash weights;
    std::vector<DynamicMeshPart> parts;
    std::array<uint16_t, kRenderStageCount + 1> part_range{};  // stage s: [range[s], range[s+1])
    std::array<uint8_t, kRenderStageCount> input_layout{};
};
struct DynamicModel {
    TagHash tag;
    std::vector<DynamicMesh> meshes;
    uint32_t bone_count = 0;
    std::array<float, 4> model_scale{1, 1, 1, 0}, model_offset{};
    std::array<float, 2> texcoord_scale{1, 1}, texcoord_offset{};
};
DynamicModel load_dynamic_model(PackageManager& pm, TagHash tag);

// The entity component that places a dynamic model (SDynamicModelComponent, inside a component
// tag of class 8080BADB) carries the materials of parts whose own technique is none: part
// variant_shader_index -> technique_map[i] = {count, start} -> techniques[start + permutation % count].
constexpr uint32_t kClassComponent = 0x8080BADB;
struct DynamicModelMaterials {
    TagHash component;  // the component tag it came from
    // condition_start (+8): first row of technique_conditions for this range. Ranges with the same
    // value share their rows (docs/PROGRESS.md 3.119).
    struct Range { uint32_t count = 0, start = 0, condition_start = 0; };
    std::vector<Range> technique_map;
    std::vector<TagHash> techniques;
    uint32_t permutation_count = 1;
    uint32_t default_permutation = 0;  // goriath: the last permutation when there are more than two
    std::map<uint32_t, std::array<float, 4>> object_defaults;  // entity channel expressions' initial constants
    // Placed by an exfil device: a component of its entity reads exfil_activation_progress. Its
    // run-time object state (shader_int, ...) is then the device's inactive state.
    bool exfil_device = false;
    // Tag sets of the model's part groups (component +0x28 Vec<8080BACC>, each a Vec<8080BAD0> of
    // {name, value} FNV-1 pairs), by part external_identifier: region = body / helmet /
    // assault_shield, permutation = uesc_elite_assault ..., damage, state (docs/PROGRESS.md 3.92).
    std::vector<std::vector<std::pair<uint32_t, uint32_t>>> part_tags;
    std::vector<std::vector<uint16_t>> technique_conditions;
    TagHash decorator_group;  // placement owner for models that omit stream 1
    TagHash technique(uint16_t variant, uint32_t permutation,
                      std::span<const std::pair<uint32_t, uint32_t>> tags = {}) const;
};

// Region permutations (docs/PROGRESS.md 3.92): an entity's selector component (class 80804034)
// lists regions (+0xE8 Vec<u32>) and entries (+0xF8 Vec<80804033>, 0x30 bytes: f32 weight,
// u32 name, +0x10 Vec<8080BAD0> conditions, +0x20 Vec<u32> permutation per region). The entry
// whose conditions all hold in the spawned character's tags gives each region its permutation;
// a part group naming permutations is drawn only when its region's permutation is among them.
// State keys (3.119): a key that some part group of the entity's models pairs with the value
// `none` (6A807A1A on the UESC helmets: {D09AD130, A9D28BB0, 4A3554B4, none} against 7CB23A4E)
// selects one of two alternate part sets. A group naming a state key is drawn only when the
// character's value, `none` when it has no such tag, is among its values.
struct RegionPermutations {
    TagHash selector;   // the entity component holding the table
    uint32_t entry = 0;  // the chosen entry's name
    std::vector<std::pair<uint32_t, uint32_t>> region_permutation;
    size_t ties = 0;     // other entries as specific as the chosen one whose conditions also hold
    std::vector<std::pair<uint32_t, uint32_t>> state;  // state key -> the character's value
};
std::optional<RegionPermutations> entity_region_permutations(PackageManager& pm, TagHash entity,
                                                             std::span<const std::pair<uint32_t, uint32_t>> tags);
// Whether the entity has a region selector component (80804034) with at least one row.
bool entity_has_region_selector(PackageManager& pm, TagHash entity);
bool part_group_visible(std::span<const std::pair<uint32_t, uint32_t>> group_tags, const RegionPermutations& regions);
std::map<uint32_t, std::array<float, 4>> entity_material_defaults(PackageManager& pm, TagHash entity);

// A combatant's weapon (docs/PROGRESS.md 3.93). The entity's weapon table (component resource class
// 80804656): +0x28 Vec<8080BACC> tag sets ({weapon_type = ...}), +0x190 Vec<8080465E> rows of 0x40
// bytes (+0x08 u32 tag set index, +0x30 Vec<80804664> whose +0x10 is the weapon entity's hash64).
// The row whose tag set holds in the spawned character's tags names the weapon entity; its
// component of resource class 808032B3 names (+0x160 hash64) the entity of the weapon's look, which
// carries the dynamic model (its root bone b_handle is held at the hand's b_r_grip).
struct EntityWeapon {
    uint32_t weapon_type = 0;
    TagHash weapon, visual;  // the weapon entity and the entity of its model
};
std::optional<EntityWeapon> entity_weapon(PackageManager& pm, TagHash entity, std::span<const std::pair<uint32_t, uint32_t>> tags);
// Model tag -> materials, from one pass over every component tag (a few seconds).
std::unordered_map<uint32_t, DynamicModelMaterials> index_dynamic_model_materials(PackageManager& pm);

// ---- Buffers / textures ---------------------------------------------------------------------
struct VertexBuffer { uint32_t stride = 0; uint16_t vtype = 0; std::vector<uint8_t> data; TagHash data_tag; };
struct IndexBuffer { bool is_32bit = false; std::vector<uint8_t> data; TagHash data_tag; };
VertexBuffer load_vertex_buffer(PackageManager& pm, TagHash header);
// The placement stream used by layout 26. Each record is SNORM16x4 position/scale,
// UNORM8x4 rotation and UNORM8x4 color. Keep the original GPU stream byte-for-byte.
inline constexpr uint32_t kClassDecoratorGroup = 0x8080857D;
struct DecoratorCluster {
    float4 min, max;
    uint32_t first_instance, instance_count, part_id;
};
struct DecoratorGroup {
    TagHash model;
    VertexBuffer instances;
    std::array<std::array<float, 4>, 6> decode{}; // extern 0x4A +0x20 through +0x70
    std::vector<uint32_t> part_offsets;    // by mesh part external_identifier, plus end sentinel
    std::vector<float4> part_distance_thresholds;
    std::vector<DecoratorCluster> clusters;
    std::vector<uint32_t> cluster_offsets; // compact groups have ranges but no legacy bounds tag
};
DecoratorGroup load_decorator_group(PackageManager& pm, TagHash tag);
IndexBuffer load_index_buffer(PackageManager& pm, TagHash header);

struct Texture {
    uint32_t dxgi_format = 0;
    uint16_t width = 0, height = 0, depth = 1, array_size = 1;
    uint16_t mip_count = 1;
    uint16_t tile_count = 1;
    float4 tile_uv{};  // atlas local UV scale (xy) and per-frame UV step (zw)
    std::vector<uint8_t> data;  // full mip chain, D3D subresource order
};
// Convert the package's mip-major stream to D3D subresource order, including a split tail.
void unpack_texture_mips(Texture& texture, std::span<const uint8_t> tail = {});
// Isolate a 2D face or volume slice for direct image display.
Texture texture_slice(const Texture& src, unsigned layer, unsigned max_dim = 0);
Texture load_texture(PackageManager& pm, TagHash header);
// Same, without the mips larger than max_dim (2D textures; others load in full). Reads only the
// small data entry when its tail mips already cover the request.
Texture load_texture(PackageManager& pm, TagHash header, uint32_t max_dim);

// ---- Vertex input layouts (from the game's render globals) ---------------------------------
struct InputElement {
    const char* semantic = "";
    uint32_t semantic_index = 0;
    uint32_t dxgi_format = 0;
    uint32_t size = 0;
    uint32_t buffer = 0;
    bool instanced = false;
};
// Index = the input_layout byte on mesh groups.
std::vector<std::vector<InputElement>> load_input_layouts(PackageManager& pm);

// ---- Render globals (class 8080B61C -> data 80808070) ---------------------------------------
// The engine's own named pipelines (deferred_shading, global_lighting, final_combine, ...),
// the scopes that fill the shared cbuffers (view -> cb12, frame -> cb13, ...), the BRDF lookup
// textures, and the global channel defaults.
struct RenderGlobals {
    TagHash tag;
    std::vector<std::pair<std::string, TagHash>> pipelines;  // name -> technique
    std::vector<std::pair<std::string, TagHash>> scopes;     // name -> scope
    TagHash specular_tint_lookup, specular_lobe_lookup, specular_lobe_3d_lookup, iridescence_lookup;
    TagHash atmosphere_noise;  // render globals data +0x40, 3D scalar noise (inferred from original CS)
    std::vector<uint32_t> channel_ids;
    std::vector<std::array<float, 4>> channel_defaults;
    TagHash pipeline(std::string_view name) const;
    TagHash scope(std::string_view name) const;
};
RenderGlobals load_render_globals(PackageManager& pm);

// Scope (class 808031DC): a technique-like set of stages with no shaders, run each frame to
// build a shared cbuffer from extern values.
enum class ScopeStage : uint8_t { Pixel, Vertex, Geometry, Hull, Compute, Domain, Count };
struct Scope {
    TagHash tag;
    std::string name;
    std::array<TechniqueStage, size_t(ScopeStage::Count)> stages;
};
Scope load_scope(PackageManager& pm, TagHash tag);

// Resource inheritance follows the technique's used_scopes bits, then its own stage.
// The mapping records sources; it never manufactures a missing texture or sampler.
struct StageResourceSources {
    std::map<uint32_t, TagHash> textures, samplers;
    std::map<uint32_t, TfxExternTexture> extern_textures, extern_uavs;
    std::map<uint32_t, TagHash> cbuffer_scopes;
};
std::vector<Scope> load_technique_scopes(PackageManager& pm, const RenderGlobals& globals, const Technique& technique);
ScopeStage scope_stage(ShaderStage stage);
StageResourceSources resolve_stage_resources(const Technique& technique, ShaderStage stage,
                                             std::span<const Scope* const> scopes);

// ---- Shader bindings (DXBC PSV0 part) ---------------------------------------------------------
// What a compiled shader binds, read from the pipeline-state-validation part dxc embeds. Lets nim
// build a root signature for a game shader without reflection DLLs.
enum class BindingType : uint8_t { Invalid, Sampler, Cbv, Srv, Uav };
enum class BindingKind : uint8_t {  // DXIL resource kind
    Invalid, Texture1D, Texture2D, Texture2DMS, Texture3D, TextureCube, Texture1DArray, Texture2DArray,
    Texture2DMSArray, TextureCubeArray, TypedBuffer, RawBuffer, StructuredBuffer, CBuffer, Sampler
};
struct ShaderBinding {
    BindingType type = BindingType::Invalid;
    BindingKind kind = BindingKind::Invalid;
    uint32_t space = 0, lower = 0, upper = 0;
};
std::vector<ShaderBinding> shader_bindings(std::span<const uint8_t> dxbc);
bool shader_uses_direct_heap(std::span<const uint8_t> dxbc);
// Vertex inputs a shader declares (DXBC ISG1 part), system values excluded.
struct ShaderInput {
    std::string semantic;
    uint32_t index = 0, reg = 0;
    bool never_written = false;  // outputs: declared, but no component is ever written
    bool never_read = false;     // inputs: declared, but no component is ever read
    uint8_t component_type = 0;  // DXBC register component type (uint32, sint32, float32)
    uint8_t component_mask = 0;
};
std::vector<ShaderInput> shader_inputs(std::span<const uint8_t> dxbc);
// Output attachments must match the original PS signature, including non-contiguous targets.
std::vector<ShaderInput> shader_outputs(std::span<const uint8_t> dxbc);

// Sampler tag -> the raw D3D12_SAMPLER_DESC it references (same layout).
struct SamplerDesc {
    uint32_t filter = 0, address_u = 1, address_v = 1, address_w = 1;
    float mip_lod_bias = 0;
    uint32_t max_anisotropy = 1, comparison_func = 1;
    float border_color[4]{};
    float min_lod = 0, max_lod = 3.402823466e+38f;
};
SamplerDesc load_sampler(PackageManager& pm, TagHash tag);

} // namespace nim
