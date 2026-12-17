#include "nim/content/asset_tags.hpp"
#include "nim/render/scene.hpp"
#include "nim/render/material_job_index.hpp"
#include "nim/render/visibility_lod.hpp"
#include "nim/render/preview_regions.hpp"
#include "nim/render/skin_precision.hpp"
#include "nim/core/profile.hpp"
#include "nim/core/parallel.hpp"
#include "nim/content/map.hpp"
#include "nim/render/game_lighting.hpp"
#include "nim/content/object_channels.hpp"

#include <d3dcompiler.h>

#include <algorithm>
#include <bit>
#include <cmath>
#include <cstring>
#include <format>
#include <future>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <unordered_set>
#include <set>
#include <stdexcept>
#include <tuple>

namespace nim {
namespace {
constexpr uint8_t kStageShadow = 4;
constexpr uint8_t kStageTransparent = 8;
constexpr uint8_t kStageDistortion = 9;
constexpr uint8_t kStageDecal = 2;
constexpr uint8_t kStageProjectedDecal = 0xFE;  // viewer pass for authored instanced decals
constexpr uint32_t kDecalBoxVertices = 36;

// The sky layer's VS returns a zero clip position when cb0[1].x is zero.
// Recognize its authored visibility expression without changing unrelated global channels.
std::array<uint8_t, 2> sky_visibility_weights(std::span<const uint8_t> code) {
    auto is_weight = [](uint8_t index) { return index >= 0x34 && index <= 0x45; };
    constexpr uint8_t saturate_to_visibility[] = {0x2A, 0x53, 1};
    auto load_weight = [&](size_t offset) {
        return code[offset] == 0x63 && is_weight(code[offset + 1]) && code[offset + 2] == 0x29 && code[offset + 3] == 0;
    };
    if (code.size() == 7 && load_weight(0) && std::ranges::equal(code.last(3), saturate_to_visibility))
        return {code[1], 0};
    if (code.size() == 12 && load_weight(0) && load_weight(4) && code[8] == 0x03 &&
        std::ranges::equal(code.last(3), saturate_to_visibility)) return {code[1], code[5]};
    return {};
}

size_t stage_slot(uint8_t stage) {
    if (stage == kStageDistortion) return 4;
    return stage == kStageDecal ? 3 : stage == kStageShadow ? 2 : stage == kStageTransparent ? 1 : 0;
}
}

// ---- math -----------------------------------------------------------------------------------------
float dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
V3 cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
V3 normalize(V3 a) {
    float l = std::sqrt(dot(a, a));
    return l > 0 ? a * (1.0f / l) : a;
}
M4 mul(const M4& a, const M4& b) {
    M4 r;
    for (int j = 0; j < 4; ++j)
        for (int i = 0; i < 4; ++i)
            r.c[j][i] = a.c[0][i] * b.c[j][0] + a.c[1][i] * b.c[j][1] + a.c[2][i] * b.c[j][2] + a.c[3][i] * b.c[j][3];
    return r;
}

ViewMatrices make_view(const View& v) {
    ViewMatrices m;
    m.eye = v.eye;
    m.fwd = normalize(v.target - v.eye);
    V3 world_up{0, 0, 1};
    if (std::fabs(dot(m.fwd, world_up)) > 0.999f) world_up = {0, 1, 0};
    m.right = normalize(cross(m.fwd, world_up));
    m.up = cross(m.right, m.fwd);
    M4 rot;  // rows: right, up, fwd (view space: x right, y up, z forward)
    rot.c[0] = {m.right.x, m.up.x, m.fwd.x, 0};
    rot.c[1] = {m.right.y, m.up.y, m.fwd.y, 0};
    rot.c[2] = {m.right.z, m.up.z, m.fwd.z, 0};
    rot.c[3] = {0, 0, 0, 1};
    const float aspect = float(v.width) / float(std::max(1u, v.height));
    m.fy = 1.0f / std::tan(v.fov_y * 0.5f);
    m.fx = m.fy / aspect;
    M4 proj;  // reversed-Z, infinite far plane: depth = near / z
    proj.c[0] = {m.fx, 0, 0, 0};
    proj.c[1] = {0, m.fy, 0, 0};
    // The jitter moves the image by whole-NDC offsets: clip.w is the view depth.
    proj.c[2] = {2 * v.jitter_x / float(std::max(1u, v.width)), -2 * v.jitter_y / float(std::max(1u, v.height)), 0, 1};
    proj.c[3] = {0, 0, v.near_z, 0};
    m.proj = proj;
    m.vp_rel = mul(proj, rot);
    M4 tr;
    tr.c[0] = {1, 0, 0, 0};
    tr.c[1] = {0, 1, 0, 0};
    tr.c[2] = {0, 0, 1, 0};
    tr.c[3] = {-v.eye.x, -v.eye.y, -v.eye.z, 1};
    m.vp_abs = mul(m.vp_rel, tr);
    m.vp_prev = m.vp_abs;
    return m;
}

void SunShadow::resize(Gpu& gpu, uint32_t n) {
    if (n == size && depth) return;
    valid = false;
    static_ok = false;
    pending_step = 0;
    static_layer.depth.Reset();
    pending.depth.Reset();
    size = n;
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = rd.Height = n;
    rd.DepthOrArraySize = rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_R32_TYPELESS;
    rd.SampleDesc.Count = 1;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    D3D12_CLEAR_VALUE cv{DXGI_FORMAT_D32_FLOAT};
    cv.DepthStencil.Depth = 0;
    depth.Reset();
    check_hr(gpu.device()->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv,
                                                   IID_PPV_ARGS(&depth)),
             "sun shadow map");
    if (!dsv_heap) {
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
        check_hr(gpu.device()->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&dsv_heap)), "sun shadow DSV heap");
    }
    dsv = dsv_heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_DEPTH_STENCIL_VIEW_DESC dd{};
    dd.Format = DXGI_FORMAT_D32_FLOAT;
    dd.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    gpu.device()->CreateDepthStencilView(depth.Get(), &dd, dsv);
}

void SunShadow::make_layer(Gpu& gpu, Layer& layer) const {
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = rd.Height = size;
    rd.DepthOrArraySize = rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_R32_TYPELESS;
    rd.SampleDesc.Count = 1;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
    D3D12_CLEAR_VALUE cv{DXGI_FORMAT_D32_FLOAT};
    cv.DepthStencil.Depth = 0;
    layer.depth.Reset();
    check_hr(gpu.device()->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_DEPTH_WRITE, &cv,
                                                   IID_PPV_ARGS(&layer.depth)),
             "sun shadow layer");
    if (!layer.heap) {
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
        check_hr(gpu.device()->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&layer.heap)), "sun shadow layer DSV heap");
    }
    layer.dsv = layer.heap->GetCPUDescriptorHandleForHeapStart();
    D3D12_DEPTH_STENCIL_VIEW_DESC dd{};
    dd.Format = DXGI_FORMAT_D32_FLOAT;
    dd.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    gpu.device()->CreateDepthStencilView(layer.depth.Get(), &dd, layer.dsv);
}

void SunShadow::fit(V3 sun_dir, V3 center, float radius) {
    vm = {};
    vm.fwd = normalize(V3{-sun_dir.x, -sun_dir.y, -sun_dir.z});
    V3 world_up{0, 0, 1};
    if (std::fabs(dot(vm.fwd, world_up)) > 0.999f) world_up = {0, 1, 0};
    vm.right = normalize(cross(vm.fwd, world_up));
    vm.up = cross(vm.right, vm.fwd);
    half = std::max(0.05f, radius);
    // Casters well outside the covered sphere (towers, overhangs) still reach it.
    const float back = radius + std::max(50.0f, radius * 4);
    range = back + radius;
    const float texel = 2 * half / float(std::max(1u, size));
    const float u = std::floor(dot(center, vm.right) / texel) * texel, v = std::floor(dot(center, vm.up) / texel) * texel;
    const float w = dot(center, vm.fwd);
    vm.eye = vm.right * u + vm.up * v + vm.fwd * (w - back);
    vm.ortho = half;
    vm.fx = vm.fy = 1 / half;
    M4 rot;
    rot.c[0] = {vm.right.x, vm.up.x, vm.fwd.x, 0};
    rot.c[1] = {vm.right.y, vm.up.y, vm.fwd.y, 0};
    rot.c[2] = {vm.right.z, vm.up.z, vm.fwd.z, 0};
    rot.c[3] = {0, 0, 0, 1};
    M4 proj;  // reversed depth: 1 at the sun's eye, 0 at `range`
    proj.c[0] = {1 / half, 0, 0, 0};
    proj.c[1] = {0, 1 / half, 0, 0};
    proj.c[2] = {0, 0, -1 / range, 0};
    proj.c[3] = {0, 0, 1, 1};
    vm.proj = proj;
    vm.vp_rel = mul(proj, rot);
    M4 tr;
    tr.c[0] = {1, 0, 0, 0};
    tr.c[1] = {0, 1, 0, 0};
    tr.c[2] = {0, 0, 1, 0};
    tr.c[3] = {-vm.eye.x, -vm.eye.y, -vm.eye.z, 1};
    vm.vp_abs = mul(vm.vp_rel, tr);
}

void SunShadow::fit_view(V3 sun_dir, V3 eye, V3 focus, V3 scene_center, float scene_radius, bool map) {
    const V3 d = focus - eye;
    const float reach = std::clamp(std::sqrt(dot(d, d)) * 0.9f, map ? 160.0f : 40.0f, 300.0f);
    if (scene_radius <= reach) fit(sun_dir, scene_center, scene_radius * 1.05f);
    else {
        const float distance = std::sqrt(dot(d, d));
        V3 center = map && distance > 1e-3f && distance < reach * 0.45f
            ? eye + d * (reach * 0.45f / distance) : focus;
        if (map) {
            constexpr float step = 4.0f;
            center = {std::round(center.x / step) * step, std::round(center.y / step) * step, std::round(center.z / step) * step};
        }
        fit(sun_dir, center, reach);
    }
}

void RainOcclusion::resize(Gpu& gpu, uint32_t n) {
    if (n == top.size && mask) return;
    top.resize(gpu, n);
    D3D12_HEAP_PROPERTIES hp{D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC rd{};
    rd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    rd.Width = rd.Height = n;
    rd.DepthOrArraySize = rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_R32_FLOAT;
    rd.SampleDesc.Count = 1;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    mask.Reset();
    check_hr(gpu.device()->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &rd, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE,
                                                   nullptr, IID_PPV_ARGS(&mask)),
             "rain occlusion mask");
    if (srv_ == UINT32_MAX) srv_ = gpu.srv().alloc(2);
    D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = DXGI_FORMAT_R32_FLOAT;
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture2D.MipLevels = 1;
    gpu.device()->CreateShaderResourceView(top.depth.Get(), &sd, gpu.srv().cpu(srv_));
    D3D12_UNORDERED_ACCESS_VIEW_DESC ud{};
    ud.Format = DXGI_FORMAT_R32_FLOAT;
    ud.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
    gpu.device()->CreateUnorderedAccessView(mask.Get(), nullptr, &ud, gpu.srv().cpu(srv_ + 1));
    valid = false;
}

void RainOcclusion::release(Gpu& gpu) {
    if (srv_ != UINT32_MAX) gpu.srv().free(srv_, 2);
    srv_ = UINT32_MAX;
    mask.Reset();
    top = SunShadow{};
    valid = false;
}

void RainOcclusion::resolve(Gpu& gpu, ID3D12GraphicsCommandList* cl) {
    ID3D12Device* dev = gpu.device();
    if (!pso_) {
        static constexpr const char* kHlsl = R"(
Texture2D<float> top : register(t0);
RWTexture2D<float> mask : register(u0);
[numthreads(8, 8, 1)] void main(uint2 id : SV_DispatchThreadID) { mask[id] = 1 - top[id]; }
)";
        ComPtr<ID3DBlob> code, err;
        if (FAILED(D3DCompile(kHlsl, std::strlen(kHlsl), "nim_rain_occlusion.hlsl", nullptr, nullptr, "main", "cs_5_0",
                              D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err)))
            throw std::runtime_error(std::format("rain occlusion shader: {}", err ? static_cast<const char*>(err->GetBufferPointer()) : "compile failed"));
        D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 1, 0, 0, 0}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 0, 0, 1}};
        D3D12_ROOT_PARAMETER param{};
        param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        param.DescriptorTable = {2, ranges};
        param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC rs{1, &param, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        ComPtr<ID3DBlob> blob;
        check_hr(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err), "rain occlusion root signature");
        check_hr(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root_)), "rain occlusion root signature");
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = root_.Get();
        pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
        check_hr(dev->CreateComputePipelineState(&pd, IID_PPV_ARGS(&pso_)), "rain occlusion pipeline");
    }
    Gpu::barrier(cl, top.depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    Gpu::barrier(cl, mask.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12DescriptorHeap* heaps[] = {gpu.srv().heap()};
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetComputeRootSignature(root_.Get());
    cl->SetPipelineState(pso_.Get());
    cl->SetComputeRootDescriptorTable(0, gpu.srv().gpu(srv_));
    cl->Dispatch((top.size + 7) / 8, (top.size + 7) / 8, 1);
    Gpu::barrier(cl, mask.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    Gpu::barrier(cl, top.depth.Get(), D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE);
}

View frame_sphere(V3 center, float radius, uint32_t w, uint32_t h, float yaw, float pitch) {
    View v;
    v.width = w;
    v.height = h;
    v.target = center;
    v.fov_y = 40.0f * 3.14159265f / 180.0f;
    const float aspect = float(w) / float(std::max(1u, h));
    const float half = std::min(v.fov_y, 2.0f * std::atan(std::tan(v.fov_y * 0.5f) * aspect)) * 0.5f;
    const float dist = radius / std::sin(half) * 0.9f;
    V3 dir{std::cos(yaw) * std::cos(pitch), std::sin(yaw) * std::cos(pitch), std::sin(pitch)};
    v.eye = center + dir * dist;
    v.near_z = std::max(0.001f, radius * 0.01f);
    return v;
}

// ---- GBuffer --------------------------------------------------------------------------------------
void GBuffer::release(Gpu& gpu) {
    if (srv_first != UINT32_MAX) gpu.srv().free(srv_first, 6);
    srv_first = UINT32_MAX;
    for (auto& r : rt) r.Reset();
    depth.Reset();
    lit.Reset();
    decal_normals.Reset();
    w_ = h_ = out_w_ = out_h_ = 0;
}

void GBuffer::resize(Gpu& gpu, uint32_t w, uint32_t h, uint32_t out_w, uint32_t out_h) {
    w = std::max(1u, w);
    h = std::max(1u, h);
    out_w = out_w ? std::max(1u, out_w) : w;
    out_h = out_h ? std::max(1u, out_h) : h;
    if (w == w_ && h == h_ && out_w == out_w_ && out_h == out_h_ && lit) return;
    release(gpu);
    w_ = w;
    h_ = h;
    out_w_ = out_w;
    out_h_ = out_h;
    ID3D12Device* dev = gpu.device();
    if (!rtv_heap_) {
        D3D12_DESCRIPTOR_HEAP_DESC hd{D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 6};
        check_hr(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtv_heap_)), "rtv heap");
        hd = {D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 2};
        check_hr(dev->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&dsv_heap_)), "dsv heap");
    }
    const UINT inc = dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    srv_first = gpu.srv().alloc(6);
    for (int i = 0; i < 4; ++i) {
        D3D12_CLEAR_VALUE cv{kFormats[i], {0, 0, 0, 0}};
        rt[i] = gpu.texture2d(w, h, kFormats[i], D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, D3D12_RESOURCE_STATE_RENDER_TARGET, &cv);
        rtv[i] = {rtv_heap_->GetCPUDescriptorHandleForHeapStart().ptr + size_t(i) * inc};
        dev->CreateRenderTargetView(rt[i].Get(), nullptr, rtv[i]);
        dev->CreateShaderResourceView(rt[i].Get(), nullptr, gpu.srv().cpu(srv_first + i));
    }
    D3D12_CLEAR_VALUE dc{kDepthFormat};
    dc.DepthStencil = {0.0f, 0};
    depth = gpu.texture2d(w, h, DXGI_FORMAT_R32G8X24_TYPELESS, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
                          D3D12_RESOURCE_STATE_DEPTH_WRITE, &dc);
    dsv = dsv_heap_->GetCPUDescriptorHandleForHeapStart();
    D3D12_DEPTH_STENCIL_VIEW_DESC dd{kDepthFormat, D3D12_DSV_DIMENSION_TEXTURE2D};
    dev->CreateDepthStencilView(depth.Get(), &dd, dsv);
    dsv_ro = {dsv.ptr + dev->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_DSV)};
    dd.Flags = D3D12_DSV_FLAG_READ_ONLY_DEPTH;
    dev->CreateDepthStencilView(depth.Get(), &dd, dsv_ro);
    D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = kDepthSrvFormat;
    sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Texture2D.MipLevels = 1;
    dev->CreateShaderResourceView(depth.Get(), &sd, gpu.srv().cpu(srv_first + 4));

    D3D12_CLEAR_VALUE lc{DXGI_FORMAT_R8G8B8A8_UNORM, {0, 0, 0, 1}};
    lit = gpu.texture2d(out_w_, out_h_, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
                        D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, &lc);
    lit_rtv = {rtv_heap_->GetCPUDescriptorHandleForHeapStart().ptr + size_t(4) * inc};
    dev->CreateRenderTargetView(lit.Get(), nullptr, lit_rtv);
    null_rtv = {rtv_heap_->GetCPUDescriptorHandleForHeapStart().ptr + size_t(5) * inc};
    D3D12_RENDER_TARGET_VIEW_DESC unused{};
    unused.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
    unused.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    dev->CreateRenderTargetView(nullptr, &unused, null_rtv);  // unused MRT slots, no backing texture
    dev->CreateShaderResourceView(lit.Get(), nullptr, gpu.srv().cpu(srv_first + 5));
}

// ---- StaticMeshScene ------------------------------------------------------------------------------
namespace {

float snorm16(const uint8_t* p) {
    int16_t v;
    std::memcpy(&v, p, 2);
    return std::max(float(v) / 32767.0f, -1.0f);
}

// G-buffer root signature (the same parameter order for static meshes and dynamic models):
//   0 PS b0 (material cbuffer)     1 VS b12 view       2 VS t2 instance data (static, root SRV)
//                                                        or VS t0-t31 table (dynamic: colour, skin, VS textures)
//   3 PS t0-t31 table              4 b1 rigid_model    5 b13 frame
//   6 VS b0 (the VS stage cbuffer) 7 VS t0-t1 + t3-t31 table (static meshes only)
// Shared cbuffers have distinct VS/PS root parameters. Static VS textures use parameter 30.
UINT scope_root_parameter(ShaderStage stage, uint32_t reg) {
    const bool vs = stage == ShaderStage::Vertex;
    if (reg == 0) return vs ? 6 : 0;
    if (reg == 12) return vs ? 1 : 7;
    if (reg == 1) return vs ? 4 : 8;
    if (reg == 13) return vs ? 5 : 9;
    if (reg >= 2 && reg <= 11) return (vs ? 10 : 20) + reg - 2;
    throw std::runtime_error("Original material scope register exceeds supported root layout");
}

ComPtr<ID3D12RootSignature> make_gbuffer_root_signature(ID3D12Device* dev, bool dynamic = false,
    const std::map<uint32_t, SamplerDesc>& vs_samplers = {}, const std::map<uint32_t, SamplerDesc>& ps_samplers = {},
    bool split_reflection = false, bool direct = false) {
    constexpr uint32_t cube_slot = 26;
    D3D12_DESCRIPTOR_RANGE ps_ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, split_reflection ? cube_slot : 32, 0, 0, 0},
                                         {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 30 - cube_slot, cube_slot + 2, 0, cube_slot + 2}};
    D3D12_DESCRIPTOR_RANGE reflection{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, cube_slot, 0, 0};
    D3D12_DESCRIPTOR_RANGE vs_dynamic{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 32, 0, 0, 0};
    D3D12_DESCRIPTOR_RANGE vs_static[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 0, 0, 0},
                                         {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 29, 3, 0, 3}};
    std::array<D3D12_ROOT_PARAMETER, 32> params{};
    for (auto stage : {ShaderStage::Vertex, ShaderStage::Pixel})
        for (UINT reg = 0; reg <= 13; ++reg) {
            auto& param = params[scope_root_parameter(stage, reg)];
            param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
            param.Descriptor = {reg, 0};
            param.ShaderVisibility = stage == ShaderStage::Vertex ? D3D12_SHADER_VISIBILITY_VERTEX : D3D12_SHADER_VISIBILITY_PIXEL;
        }
    params[2].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    if (dynamic) {
        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[2].DescriptorTable = {1, &vs_dynamic};
    } else {
        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[2].Descriptor = {2, 0};
        params[30].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        params[30].DescriptorTable = {2, vs_static};
        params[30].ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    }
    params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[3].DescriptorTable = {split_reflection ? 2u : 1u, ps_ranges};
    params[3].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    const UINT base_params = dynamic ? 30 : 31;
    if (split_reflection) {
        auto& cube = params[base_params];
        cube.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
        cube.DescriptorTable = {1, &reflection};
        cube.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    }
    std::vector<D3D12_STATIC_SAMPLER_DESC> samplers;
    for (bool vs : {true, false}) {
        for (const auto& [reg, source] : vs ? vs_samplers : ps_samplers) {
            D3D12_STATIC_SAMPLER_DESC desc{};
            desc.Filter = D3D12_FILTER(source.filter);
            desc.AddressU = D3D12_TEXTURE_ADDRESS_MODE(source.address_u);
            desc.AddressV = D3D12_TEXTURE_ADDRESS_MODE(source.address_v);
            desc.AddressW = D3D12_TEXTURE_ADDRESS_MODE(source.address_w);
            desc.MipLODBias = source.mip_lod_bias;
            desc.MaxAnisotropy = source.max_anisotropy;
            desc.ComparisonFunc = D3D12_COMPARISON_FUNC(source.comparison_func);
            desc.MinLOD = source.min_lod;
            desc.MaxLOD = source.max_lod;
            desc.ShaderRegister = reg;
            desc.ShaderVisibility = vs ? D3D12_SHADER_VISIBILITY_VERTEX : D3D12_SHADER_VISIBILITY_PIXEL;
            const float4 border{source.border_color[0], source.border_color[1], source.border_color[2], source.border_color[3]};
            if (border == float4{0, 0, 0, 0}) desc.BorderColor = D3D12_STATIC_BORDER_COLOR_TRANSPARENT_BLACK;
            else if (border == float4{0, 0, 0, 1}) desc.BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK;
            else if (border == float4{1, 1, 1, 1}) desc.BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_WHITE;
            else throw std::runtime_error("Original sampler requires dynamic border-color support");
            samplers.push_back(desc);
        }
    }
    D3D12_ROOT_SIGNATURE_DESC desc{base_params + uint32_t(split_reflection), params.data(), UINT(samplers.size()), samplers.data(),
        D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
    if (direct) desc.Flags |= D3D12_ROOT_SIGNATURE_FLAG_CBV_SRV_UAV_HEAP_DIRECTLY_INDEXED | D3D12_ROOT_SIGNATURE_FLAG_SAMPLER_HEAP_DIRECTLY_INDEXED;
    ComPtr<ID3DBlob> blob, errors;
    check_hr(D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &errors), "Original material root signature");
    ComPtr<ID3D12RootSignature> signature;
    check_hr(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&signature)), "Original material root signature");
    return signature;
}

// The engine's blend states for render targets 0..4 (from goriath's dump of the state table; indexed
// by the technique's blend state byte): enable, src, dst, op, src alpha, dst alpha, op alpha, write mask.
struct BlendRow { uint8_t enable, src, dst, op, src_a, dst_a, op_a, mask; };
constexpr BlendRow kBlendStates[90][5] = {
    {{0,2,1,1,2,1,1,15}, {0,2,1,1,2,1,1,15}, {0,2,1,1,2,1,1,15}, {0,2,1,1,2,1,1,15}, {0,2,1,1,2,1,1,15}},
    {{0,2,1,1,2,1,1,15}, {0,2,1,1,2,1,1,15}, {0,2,1,1,2,1,1,15}, {0,2,1,1,2,1,1,15}, {0,2,1,1,2,1,1,15}},
    {{1,2,2,1,2,2,1,15}, {1,2,2,1,2,2,1,15}, {1,2,2,1,2,2,1,15}, {1,2,2,1,2,2,1,15}, {1,5,6,1,5,6,1,15}},
    {{1,9,1,1,7,1,1,15}, {1,9,1,1,7,1,1,15}, {1,9,1,1,7,1,1,15}, {1,9,1,1,7,1,1,15}, {1,5,6,1,5,6,1,15}},
    {{1,9,3,1,7,5,1,15}, {1,9,3,1,7,5,1,15}, {1,9,3,1,7,5,1,15}, {1,9,3,1,7,5,1,15}, {1,5,6,1,5,6,1,15}},
    {{1,2,5,1,2,5,1,15}, {1,2,5,1,2,5,1,15}, {1,2,5,1,2,5,1,15}, {1,2,5,1,2,5,1,15}, {1,5,6,1,5,6,1,15}},
    {{1,2,5,1,7,1,1,15}, {1,2,5,1,7,1,1,15}, {1,2,5,1,7,1,1,15}, {1,2,5,1,7,1,1,15}, {1,5,6,1,5,6,1,15}},
    {{1,7,2,1,7,1,1,15}, {1,7,2,1,7,1,1,15}, {1,7,2,1,7,1,1,15}, {1,7,2,1,7,1,1,15}, {1,5,6,1,5,6,1,15}},
    {{1,2,6,1,2,6,1,15}, {1,2,6,1,2,6,1,15}, {1,2,6,1,2,6,1,15}, {1,2,6,1,2,6,1,15}, {1,5,6,1,5,6,1,15}},
    {{1,2,2,4,2,2,4,15}, {1,2,2,4,2,2,4,15}, {1,2,2,4,2,2,4,15}, {1,2,2,4,2,2,4,15}, {1,5,6,1,5,6,1,15}},
    {{1,2,2,5,2,2,5,15}, {1,2,2,5,2,2,5,15}, {1,2,2,5,2,2,5,15}, {1,2,2,5,2,2,5,15}, {1,5,6,1,5,6,1,15}},
    {{1,9,2,1,7,2,1,15}, {1,9,2,1,7,2,1,15}, {1,9,2,1,7,2,1,15}, {1,9,2,1,7,2,1,15}, {1,5,6,1,5,6,1,15}},
    {{1,5,6,1,5,6,1,15}, {1,5,6,1,5,6,1,15}, {1,5,6,1,5,6,1,15}, {1,5,6,1,5,6,1,15}, {1,5,6,1,5,6,1,15}},
    {{1,14,15,1,14,15,1,15}, {1,14,15,1,14,15,1,15}, {1,14,15,1,14,15,1,15}, {1,14,15,1,14,15,1,15}, {1,5,6,1,5,6,1,15}},
    {{1,6,5,1,6,5,1,15}, {1,6,5,1,6,5,1,15}, {1,6,5,1,6,5,1,15}, {1,6,5,1,6,5,1,15}, {1,5,6,1,5,6,1,15}},
    {{1,7,8,1,2,1,1,15}, {1,7,8,1,2,1,1,15}, {1,7,8,1,2,1,1,15}, {1,7,8,1,2,1,1,15}, {1,5,6,1,5,6,1,15}},
    {{1,2,6,1,1,6,1,15}, {1,2,6,1,1,6,1,15}, {1,2,6,1,1,6,1,15}, {1,2,6,1,1,6,1,15}, {1,5,6,1,5,6,1,15}},
    {{0,2,1,1,2,1,1,1}, {0,2,1,1,2,1,1,1}, {0,2,1,1,2,1,1,1}, {0,2,1,1,2,1,1,1}, {0,2,1,1,2,1,1,15}},
    {{0,2,1,1,2,1,1,2}, {0,2,1,1,2,1,1,2}, {0,2,1,1,2,1,1,2}, {0,2,1,1,2,1,1,2}, {0,2,1,1,2,1,1,15}},
    {{0,2,1,1,2,1,1,4}, {0,2,1,1,2,1,1,4}, {0,2,1,1,2,1,1,4}, {0,2,1,1,2,1,1,4}, {0,2,1,1,2,1,1,15}},
    {{0,2,1,1,2,1,1,8}, {0,2,1,1,2,1,1,8}, {0,2,1,1,2,1,1,8}, {0,2,1,1,2,1,1,8}, {0,2,1,1,2,1,1,15}},
    {{0,2,1,1,2,1,1,6}, {0,2,1,1,2,1,1,6}, {0,2,1,1,2,1,1,6}, {0,2,1,1,2,1,1,6}, {0,2,1,1,2,1,1,15}},
    {{1,2,5,1,1,2,1,7}, {1,2,5,1,1,2,1,0}, {1,2,5,1,1,2,1,0}, {1,2,5,1,1,2,1,0}, {1,5,6,1,5,6,1,15}},
    {{1,2,5,1,1,2,1,7}, {1,2,5,1,1,2,1,7}, {1,2,5,1,1,2,1,0}, {1,2,5,1,1,2,1,0}, {1,5,6,1,5,6,1,15}},
    {{1,2,5,1,1,2,1,7}, {1,2,5,1,1,2,1,7}, {1,2,5,1,1,2,1,2}, {1,2,5,1,1,2,1,0}, {1,5,6,1,5,6,1,15}},
    {{1,2,5,1,1,2,1,7}, {1,2,5,1,1,2,1,7}, {1,2,5,1,1,2,1,1}, {1,2,5,1,1,2,1,0}, {1,5,6,1,5,6,1,15}},
    {{1,2,5,1,1,2,1,7}, {1,2,5,1,1,2,1,7}, {1,2,5,1,1,2,1,5}, {1,2,5,1,1,2,1,0}, {1,5,6,1,5,6,1,15}},
    {{1,2,5,1,1,2,1,7}, {1,2,5,1,1,2,1,7}, {1,2,5,1,1,2,1,7}, {1,2,5,1,1,2,1,0}, {1,5,6,1,5,6,1,15}},
    {{1,2,5,1,1,2,1,7}, {1,2,5,1,1,2,1,0}, {1,2,5,1,1,2,1,2}, {1,2,5,1,1,2,1,0}, {1,5,6,1,5,6,1,15}},
    {{1,2,5,1,1,2,1,7}, {1,2,5,1,1,2,1,0}, {1,2,5,1,1,2,1,1}, {1,2,5,1,1,2,1,0}, {1,5,6,1,5,6,1,15}},
    {{1,2,5,1,1,2,1,0}, {1,2,5,1,1,2,1,7}, {1,2,5,1,1,2,1,0}, {1,2,5,1,1,2,1,0}, {1,5,6,1,5,6,1,15}},
    {{1,2,5,1,1,2,1,0}, {1,2,5,1,1,2,1,7}, {1,2,5,1,1,2,1,3}, {1,2,5,1,1,2,1,0}, {1,5,6,1,5,6,1,15}},
    {{1,2,5,1,1,2,1,0}, {1,2,5,1,1,2,1,7}, {1,2,5,1,1,2,1,1}, {1,2,5,1,1,2,1,0}, {1,5,6,1,5,6,1,15}},
    {{1,2,5,1,1,2,1,0}, {1,2,5,1,1,2,1,7}, {1,2,5,1,1,2,1,2}, {1,2,5,1,1,2,1,0}, {1,5,6,1,5,6,1,15}},
    {{1,2,5,1,1,2,1,0}, {1,2,5,1,1,2,1,0}, {1,2,5,1,1,2,1,1}, {1,2,5,1,1,2,1,0}, {1,5,6,1,5,6,1,15}},
    {{1,2,5,1,1,2,1,0}, {1,2,5,1,1,2,1,0}, {1,2,5,1,1,2,1,2}, {1,2,5,1,1,2,1,0}, {1,5,6,1,5,6,1,15}},
    {{0,2,1,1,2,1,1,7}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}},
    {{0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,7}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}},
    {{0,2,1,1,2,1,1,8}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}},
    {{0,2,1,1,2,1,1,7}, {0,2,1,1,2,1,1,7}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}},
    {{0,2,1,1,2,1,1,7}, {0,2,1,1,2,1,1,7}, {0,2,1,1,2,1,1,2}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}},
    {{0,2,1,1,2,1,1,7}, {0,2,1,1,2,1,1,7}, {0,2,1,1,2,1,1,7}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}},
    {{0,2,1,1,2,1,1,7}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,2}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}},
    {{0,2,1,1,2,1,1,7}, {0,2,1,1,2,1,1,15}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}},
    {{0,2,1,1,2,1,1,7}, {0,2,1,1,2,1,1,7}, {0,2,1,1,2,1,1,5}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}},
    {{0,2,1,1,2,1,1,7}, {0,2,1,1,2,1,1,15}, {0,2,1,1,2,1,1,7}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}},
    {{0,2,1,1,2,1,1,7}, {0,2,1,1,2,1,1,8}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}},
    {{0,2,1,1,2,1,1,7}, {0,2,1,1,2,1,1,8}, {0,2,1,1,2,1,1,7}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}},
    {{0,2,1,1,2,1,1,15}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}},
    {{0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}},
    {{0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}, {0,2,1,1,2,1,1,5}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}},
    {{0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}, {0,2,1,1,2,1,1,7}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}},
    {{0,2,1,1,2,1,1,8}, {0,2,1,1,2,1,1,7}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}},
    {{0,2,1,1,2,1,1,8}, {0,2,1,1,2,1,1,15}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}},
    {{0,2,1,1,2,1,1,15}, {0,2,1,1,2,1,1,7}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}},
    {{0,2,1,1,2,1,1,15}, {0,2,1,1,2,1,1,5}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}},
    {{0,2,1,1,2,1,1,15}, {0,2,1,1,2,1,1,2}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}},
    {{0,2,1,1,2,1,1,15}, {0,2,1,1,2,1,1,7}, {0,2,1,1,2,1,1,7}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}},
    {{0,2,1,1,2,1,1,15}, {0,2,1,1,2,1,1,15}, {0,2,1,1,2,1,1,7}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}},
    {{0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,7}, {0,2,1,1,2,1,1,2}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}},
    {{0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,5}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}},
    {{0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,1}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}},
    {{0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,2}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}},
    {{0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,4}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}},
    {{0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,6}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}},
    {{0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,7}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}},
    {{0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}, {0,2,1,1,2,1,1,4}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}},
    {{0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}, {0,2,1,1,2,1,1,2}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}},
    {{0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}, {0,2,1,1,2,1,1,6}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}},
    {{0,2,1,1,2,1,1,7}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,4}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}},
    {{0,2,1,1,2,1,1,7}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,5}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}},
    {{0,2,1,1,2,1,1,7}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,6}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}},
    {{0,2,1,1,2,1,1,7}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,7}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}},
    {{0,2,1,1,2,1,1,7}, {0,2,1,1,2,1,1,15}, {0,2,1,1,2,1,1,4}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}},
    {{0,2,1,1,2,1,1,7}, {0,2,1,1,2,1,1,15}, {0,2,1,1,2,1,1,2}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}},
    {{0,2,1,1,2,1,1,7}, {0,2,1,1,2,1,1,15}, {0,2,1,1,2,1,1,6}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}},
    {{1,9,1,1,1,2,1,7}, {1,9,1,1,1,2,1,0}, {1,9,1,1,1,2,1,0}, {1,9,1,1,1,2,1,0}, {1,5,6,1,5,6,1,15}},
    {{1,9,3,1,1,2,1,7}, {1,9,3,1,1,2,1,0}, {1,9,3,1,1,2,1,0}, {1,9,3,1,1,2,1,0}, {1,5,6,1,5,6,1,15}},
    {{0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}},
    {{1,7,2,1,1,2,1,7}, {1,7,2,1,1,2,1,7}, {1,7,2,1,1,2,1,7}, {1,7,2,1,1,2,1,7}, {1,5,6,1,5,6,1,15}},
    {{1,8,2,1,1,2,1,7}, {1,8,2,1,1,2,1,7}, {1,8,2,1,1,2,1,7}, {1,8,2,1,1,2,1,7}, {1,5,6,1,5,6,1,15}},
    {{1,1,7,1,1,2,1,7}, {1,1,7,1,1,2,1,7}, {1,1,7,1,1,2,1,7}, {1,1,7,1,1,2,1,7}, {1,5,6,1,5,6,1,15}},
    {{1,1,8,1,1,2,1,7}, {1,1,8,1,1,2,1,7}, {1,1,8,1,1,2,1,7}, {1,1,8,1,1,2,1,7}, {1,5,6,1,5,6,1,15}},
    {{1,1,6,1,2,6,1,15}, {1,1,6,1,2,6,1,15}, {1,1,6,1,2,6,1,15}, {1,1,6,1,2,6,1,15}, {1,5,6,1,5,6,1,15}},
    {{1,2,6,1,2,6,1,7}, {1,2,6,1,2,6,1,7}, {1,2,6,1,2,6,1,7}, {1,2,6,1,2,6,1,7}, {1,5,6,1,5,6,1,15}},
    {{1,2,6,1,2,6,1,8}, {1,2,6,1,2,6,1,8}, {1,2,6,1,2,6,1,8}, {1,2,6,1,2,6,1,8}, {1,5,6,1,5,6,1,8}},
    {{1,16,17,1,18,19,1,15}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,0}, {0,2,1,1,2,1,1,15}},
    {{1,2,6,1,1,6,1,15}, {1,2,6,1,1,6,1,15}, {1,2,2,1,2,2,1,15}, {1,2,2,1,2,2,1,15}, {0,2,1,1,2,1,1,15}},
    {{1,2,6,1,1,6,1,15}, {1,2,6,1,1,6,1,15}, {1,1,6,1,1,6,1,15}, {1,1,6,1,1,6,1,15}, {1,5,6,1,5,6,1,15}},
    {{1,2,2,3,2,2,3,15}, {1,2,2,3,2,2,3,15}, {1,2,2,3,2,2,3,15}, {1,2,2,3,2,2,3,15}, {1,5,6,1,5,6,1,15}},
};

D3D12_RENDER_TARGET_BLEND_DESC blend_desc(int index, int rt = 0) {
    D3D12_RENDER_TARGET_BLEND_DESC d{};
    d.RenderTargetWriteMask = 0xF;
    d.SrcBlend = d.SrcBlendAlpha = D3D12_BLEND_ONE;
    d.DestBlend = d.DestBlendAlpha = D3D12_BLEND_ZERO;
    d.BlendOp = d.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    d.LogicOp = D3D12_LOGIC_OP_NOOP;
    if (index < 0 || index >= int(std::size(kBlendStates)))
        throw std::runtime_error(std::format("Missing original blend state {}", index));
    const BlendRow& b = kBlendStates[index][rt];
    d.BlendEnable = b.enable;
    d.SrcBlend = D3D12_BLEND(b.src);
    d.DestBlend = D3D12_BLEND(b.dst);
    d.BlendOp = D3D12_BLEND_OP(b.op);
    d.SrcBlendAlpha = D3D12_BLEND(b.src_a);
    d.DestBlendAlpha = D3D12_BLEND(b.dst_a);
    d.BlendOpAlpha = D3D12_BLEND_OP(b.op_a);
    d.RenderTargetWriteMask = b.mask;
    return d;
}

// A texture SRV matching what the shader declares at that register.
void create_texture_srv(ID3D12Device* dev, ID3D12Resource* r, BindingKind kind, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    if (r) write_game_srv(dev, {r}, kind, h);
    else write_null_srv(dev, kind, h);
}

std::map<uint32_t, BindingKind> srv_kinds(std::span<const uint8_t> code) {
    std::map<uint32_t, BindingKind> out;
    for (const auto& b : shader_bindings(code))
        if (b.type == BindingType::Srv && b.space == 0)
            for (uint32_t r = b.lower; r <= b.upper && r < 32; ++r) out[r] = b.kind;
    return out;
}

void create_buffer_srv(ID3D12Device* dev, ID3D12Resource* r, DXGI_FORMAT fmt, UINT elements, D3D12_CPU_DESCRIPTOR_HANDLE h,
                       uint64_t first_element = 0) {
    D3D12_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = fmt;
    sd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Buffer.FirstElement = first_element;
    sd.Buffer.NumElements = std::max<UINT>(1, elements);
    dev->CreateShaderResourceView(r, &sd, h);
}
// An RGBA8 / R32 typed view of an arena range (offsets are 256-aligned, so element-aligned).
void create_buffer_srv(ID3D12Device* dev, const GpuBuffer& b, DXGI_FORMAT fmt, D3D12_CPU_DESCRIPTOR_HANDLE h) {
    create_buffer_srv(dev, b.resource.Get(), fmt, UINT(b.size / 4), h, b.offset / 4);
}


} // namespace

D3D12_RENDER_TARGET_BLEND_DESC engine_blend_desc(int index, int rt) { return blend_desc(index, rt); }


const std::map<std::string, std::string>& StaticMeshScene::estimates() const {
    static const std::map<std::string, std::string> none;
    return material_externs_ ? material_externs_->estimates() : none;
}

void StaticMeshScene::set_render_inputs(const ExternStore& inputs) {
    if (!material_externs_) throw std::runtime_error("No scene is loaded");
    *material_externs_ = inputs;
    global_base_ = inputs.channels;
    if (inputs.has(ext::Frame, 0x28, 4)) material_emissive_gain_ = inputs.get_f(ext::Frame, 0x28);
    if (inputs.has(ext::Frame, 0x10, 4)) material_time_of_day_ = inputs.get_f(ext::Frame, 0x10);
}

void StaticMeshScene::set_material_frame(float seconds, float delta_seconds) {
    material_time_ = std::isfinite(seconds) ? std::max(0.0f, seconds) : 0;
    material_delta_ = std::isfinite(delta_seconds) ? std::max(0.0f, delta_seconds) : 0;
}

void StaticMeshScene::release(Gpu& gpu) {
    ++shadow_generation_;
    ++static_shadow_generation_;
    // A failed upload leaves texture copies recorded on the immediate list; run them while their
    // resources are still alive, or the next flush page-faults the GPU (device removed).
    if (!gpu.removed() && (!items_.empty() || !sets_.empty())) {
        try {
            gpu.flush();
        } catch (...) {
        }
    }
    for (auto& it : items_)
        if (it.owns_srv) gpu.srv().free(it.srv_first, kItemSrvs * it.srv_copies);
    for (const auto& set : sets_)
        if (set.heap_model_srv != UINT32_MAX) gpu.srv().free(set.heap_model_srv, 1);
    for (auto& p : pending_pipelines_) p.future.wait();  // compiling with this scene's root signatures
    pending_pipelines_.clear();
    transparent_draw_scratch_.clear();
    items_.clear();
    direct_materials_ = false;
    transparent_items_.clear();
    distortion_items_.clear();
    distortion_draws_ = 0;
    decal_items_.clear();
    projected_decal_items_.clear();
    standalone_decal_ = false;
    table_cache_.clear();
    scopes_resolved_ = false;
    scope_defs_.clear();
    cull_groups_.clear();
    patrol_drones_active_ = false;
    curtains_.clear();
    curtain_eye_.reset();
    uncullable_opaque_.clear();
    visibility_ = {};
    moving_shadow_items_.clear();
    moving_shadow_uncullable_.clear();
    moving_shadow_groups_.clear();
    moving_casters_generation_ = UINT64_MAX;
    for (auto& bundle : draw_bundles_) bundle = {};
    instance_total_ = 0;
    for (const auto& entry : authored_heap_views_) gpu.srv().free(entry.second, 1);
    authored_heap_views_.clear();
    texture_cache_.clear();
    geometry_cache_.clear();
    constant_cache_.clear();
    reflection_cache_.clear();
    root_cache_.clear();
    pipeline_cache_.clear();
    info_.clear();
    world_transparent_draws_ = 0;
    sky_transparent_draws_ = 0;
    transparent_local_reflections_ = transparent_sky_reflections_ = transparent_local_probes_ = 0;
    transparent_probe_cache_.clear();
    transparent_probe_gen_ = UINT64_MAX;
    channels_.clear();
    channel_overrides_.clear();
    channel_defaults_.clear();
    material_addresses_.clear();
    material_time_ = material_delta_ = 0;
    material_time_of_day_ = 0.5f;
    white_color_ = {};
    zero_color_ = {};
    arena_.reset();
    material_externs_.reset();
    sets_.clear();
    notes_.clear();
    map_geometry_ = dynamic_ = dynamic_parts_ = assembled_ = false;
    skinned_ = skin_dirty_ = false;
    skin_poses_.clear();
    pending_equipment_.clear();
    actors_.clear();
    adding_actor_ = -1;
    tag_ = TagHash();
}

namespace {

// Shaders, material cbuffer (the PS stage's TFX over its init values) and textures of one draw.
// Channel inputs must come from component-authored defaults or an explicitly supplied object state.
struct ChannelContext {
    const ChannelValues* overrides = nullptr;
    std::map<uint32_t, ChannelUse>* uses = nullptr;
    const ChannelValues* defaults = nullptr;
    const ExternStore* estimates = nullptr;  // where an unauthored channel's estimate is reported
    // The object's world position (its placement's translation), for interpolated_world_position.
    const float4* world_position = nullptr;
    // A model of an exfil device (DynamicModelMaterials::exfil_device): with no activation state
    // supplied the device is inactive, so its unset run-time state reads 0, not the generic 1.
    bool exfil_device = false;
};
// fnv1("interpolated_world_position"): where the object is. Materials rotate / scale their
// vertices about it; unset, the pivot is somewhere else and the object swings around it.
constexpr uint32_t kInterpolatedWorldPosition = 0xA7A7FE43;
constexpr uint32_t kExfilActivationProgress = 0x4AE64998;
constexpr uint32_t kShieldDeployChannel = 0x1B151BAB;         // unnamed; the assault shield parts' VS reads it
constexpr uint32_t kAssaultShieldRecentDamage = 0xEB766AE0;   // fnv1("assault_shield_recent_damage")
bool reads_object_position(const TechniqueStage& stage) {
    return disassemble_tfx(stage.bytecode).find("push_object_channel A7 A7 FE 43") != std::string::npos;
}
TfxEnvironment with_channels(const TfxEnvironment& base, const ChannelContext& cc, bool vs) {
    TfxEnvironment env = base;
    env.object_channel = [cc, vs](uint32_t h) {
        const float4* value = nullptr;
        if (cc.defaults)
            if (auto it = cc.defaults->find(h); it != cc.defaults->end()) value = &it->second;
        // The UESC assault's shield (docs/PROGRESS.md 3.88): its parts' VS collapses every vertex
        // while channel 1B151BAB is 0 (the authored default, the stowed shield); the shield
        // component's sequence raises it at run time. Shown deployed, without recent damage.
        static const float4 shield_deployed{1, 1, 1, 1}, shield_undamaged{};
        if (h == kShieldDeployChannel || h == kAssaultShieldRecentDamage) {
            const bool deploy = h == kShieldDeployChannel;
            value = deploy ? &shield_deployed : &shield_undamaged;
            if (cc.estimates && cc.estimates->first_note(uint64_t(1) << 60 | h))
                cc.estimates->note_estimate(deploy ? "object channel 1B151BAB (shield deployed) = 1" : "object channel assault_shield_recent_damage = 0",
                                            deploy ? "run-time state the assault's shield component raises (authored default 0 hides the shield)"
                                                   : "no damage is simulated");
        }
        if (cc.overrides)
            if (auto it = cc.overrides->find(h); it != cc.overrides->end()) value = &it->second;
        static const float4 unset{1, 1, 1, 1};
        static const float4 inactive{};
        if (!value && h == kInterpolatedWorldPosition && cc.world_position) value = cc.world_position;
        if (!value && cc.exfil_device) {
            value = &inactive;
            if (cc.estimates && cc.estimates->first_note(uint64_t(1) << 61 | h))
                cc.estimates->note_estimate(std::format("exfil device object channel {:08X} ({}) = 0", h, object_channel_name(h) ? object_channel_name(h) : "unnamed"),
                                            "the model's entity reads exfil_activation_progress; no activation state was supplied, so the device is inactive");
        }
        if (!value && h == kExfilActivationProgress) {
            value = &inactive;
            if (cc.estimates && cc.estimates->first_note(uint64_t(1) << 62 | h))
                cc.estimates->note_estimate("object channel exfil_activation_progress = 0",
                                            "no exfil activation state was supplied; the preview starts inactive");
        }
        if (!value) {
            // No component default and no override: the channel is set at run time by gameplay.
            if (!cc.estimates) throw std::runtime_error(std::format("Missing engine object channel {:08X}", h));
            if (!cc.estimates->first_note(uint64_t(1) << 62 | h)) value = &unset;
            else cc.estimates->note_estimate(std::format("object channel {:08X} ({}) = 1", h, object_channel_name(h) ? object_channel_name(h) : "unnamed"),
                                        "run-time object state with no authored default: 1 (goriath's unset channel)");
            value = &unset;
        }
        const float4 v = *value;
        if (cc.uses) {
            // Materials evaluate on worker threads (update_materials): one writer at a time.
            static std::shared_mutex uses_mutex;
            {
                // Already recorded with this stage and value (every frame after the first): no change.
                std::shared_lock read(uses_mutex);
                if (const auto it = cc.uses->find(h); it != cc.uses->end() && (vs ? it->second.vs : it->second.ps) &&
                    (it->second.value == v || (vs && it->second.ps)))
                    return v;
            }
            std::lock_guard lock(uses_mutex);
            ChannelUse& u = (*cc.uses)[h];
            if (vs) u.vs = true;
            else u.ps = true;
            if (!vs || !u.ps) u.value = v;
        }
        return v;
    };
    return env;
}

void prepare_material_inputs(PackageManager& pm, PreparedMesh& mesh, const ChannelValues* channels) {
    if (channels) mesh.channel_overrides = *channels;
    auto globals = load_render_globals(pm);
    auto global_channels = std::make_shared<std::vector<float4>>(std::move(globals.channel_defaults));
    auto scopes = std::make_shared<std::vector<Scope>>();
    scopes->reserve(globals.scopes.size());
    for (const auto& [name, tag] : globals.scopes) scopes->push_back(load_scope(pm, tag));
    mesh.global_channels = std::move(global_channels);
    mesh.scopes = std::move(scopes);

}

struct TextureCache {
    std::unordered_map<uint32_t, std::shared_ptr<const Texture>> local;
    PrepareCache* shared = nullptr;
};
std::shared_ptr<const Texture> cached_texture(PackageManager& pm, TagHash tag, TextureCache& cache) {
    ProfileScope profile("prepare.texture_cache");
    if (cache.shared) {
        auto& map = cache.shared->textures;
        std::shared_future<std::shared_ptr<const Texture>> result;
        {
            std::shared_lock lock(*cache.shared->texture_mutex);
            if (auto it = map.find(tag.value); it != map.end()) result = it->second;
        }
        if (result.valid()) {
            Profile::instance().count("prepare.texture_cache_hits");
            return result.get();
        }
        std::promise<std::shared_ptr<const Texture>> pending;
        {
            std::unique_lock lock(*cache.shared->texture_mutex);
            const auto [it, first] = map.try_emplace(tag.value, pending.get_future().share());
            if (!first) result = it->second;
        }
        if (result.valid()) {
            Profile::instance().count("prepare.texture_cache_hits");
            return result.get();
        }
        Profile::instance().count("prepare.texture_cache_misses");
        try {
            auto texture = std::make_shared<const Texture>(load_texture(pm, tag, cache.shared->max_texture_dim));
            pending.set_value(texture);
            return texture;
        } catch (...) {
            pending.set_exception(std::current_exception());
            throw;
        }
    }
    if (auto it = cache.local.find(tag.value); it != cache.local.end()) return it->second;
    auto texture = std::make_shared<const Texture>(load_texture(pm, tag));
    return cache.local.emplace(tag.value, texture).first->second;
}

PreparedMesh::Group build_group(PackageManager& pm, const Technique& tech, const StaticMeshPart& part,
                                uint16_t part_index, uint8_t input_layout,
                                TextureCache& texture_cache, std::shared_ptr<const std::vector<Scope>> available_scopes,
                                bool validate_entity_resources = false) {
    PreparedMesh::Group g;
    g.part = part;
    g.input_layout = input_layout;
    g.blend = tech.blend_state();
    g.raster = (tech.states & 0x800000) ? int((tech.states >> 16) & 0x7F) : -1;
    const auto& vs_stage = tech.stage(ShaderStage::Vertex);
    const auto& ps_stage = tech.stage(ShaderStage::Pixel);
    g.vs_material = vs_stage;
    g.ps_material = ps_stage;
    std::vector<const Scope*> scope_ptrs;
    const auto& scopes = *available_scopes;
    for (size_t bit = 0; bit < 64; ++bit) {
        if (!(tech.used_scopes & (uint64_t{1} << bit))) continue;
        if (bit >= scopes.size()) throw std::runtime_error("Unknown original scope index");
        scope_ptrs.push_back(&scopes[bit]);
    }
    g.scopes = std::move(available_scopes);
    g.vs = load_shader_bytecode(pm, vs_stage.shader);
    if (!ps_stage.shader.is_none()) g.ps = load_shader_bytecode(pm, ps_stage.shader);
    g.vs_sources = resolve_stage_resources(tech, ShaderStage::Vertex, scope_ptrs);
    g.ps_sources = resolve_stage_resources(tech, ShaderStage::Pixel, scope_ptrs);
    for (const auto& [slot, tag] : g.vs_sources.samplers) g.vs_samplers[slot] = load_sampler(pm, tag);
    for (const auto& [slot, tag] : g.ps_sources.samplers) g.ps_samplers[slot] = load_sampler(pm, tag);
    auto& info = g.info;
    info.part = part_index;
    info.index_count = part.index_count;
    info.technique = tech.tag;
    info.vs = vs_stage.shader;
    info.ps = ps_stage.shader;
    if (validate_entity_resources && !g.ps.empty()) {
        const auto bindings = shader_bindings(g.ps);
        const auto has_cb = [&](uint32_t reg) {
            return std::any_of(bindings.begin(), bindings.end(), [&](const auto& b) {
                return b.type == BindingType::Cbv && b.lower == reg;
            });
        };
        const bool engine_reflection = has_cb(3) && has_cb(8);
        for (const auto& b : bindings) {
            if (b.type != BindingType::Srv) continue;
            for (uint32_t slot = b.lower; slot <= b.upper; ++slot)
                if (!g.ps_sources.textures.contains(slot) && !g.ps_sources.extern_textures.contains(slot) &&
                    !(engine_reflection && (slot == 26 || slot == 27) && b.kind == BindingKind::TextureCube))
                    throw std::runtime_error(std::format("{}: missing original PS t{}", tech.tag.str(), slot));
        }
    }

    g.cb0.assign(ps_stage.cbuffer_init.begin(), ps_stage.cbuffer_init.end());
    info.cbuffer_regs = g.cb0.size();
    g.cb0.resize(std::max<size_t>(g.cb0.size(), 128));
    if (!ps_stage.bytecode.empty()) {
        TfxResult r = inspect_tfx_bindings(ps_stage.bytecode);
        info.vm_instructions = r.instructions;
        info.stubbed_ops = r.unsupported;
        info.extern_textures = r.extern_textures;
        g.ps_live = true;
    }

    for (const auto& [slot, tag] : g.ps_sources.textures) {
        const TextureBinding tb{slot, tag};
        SceneTextureInfo ti{tb.slot, tb.texture, 0, 0, 0, 0, {}};
        auto tx = cached_texture(pm, tb.texture, texture_cache);
        ti.format = tx->dxgi_format;
        ti.width = tx->width;
        ti.height = tx->height;
        ti.mips = tx->mip_count;
        g.textures[tb.slot] = std::move(tx);
        info.textures.push_back(std::move(ti));
    }

    // The VS stage has its own cbuffer and textures (vertex animation: wind, noise volumes).
    g.vs_cb0.assign(vs_stage.cbuffer_init.begin(), vs_stage.cbuffer_init.end());
    g.vs_cb0.resize(std::max<size_t>(g.vs_cb0.size(), 128));
    if (!vs_stage.bytecode.empty()) {
        const auto result = inspect_tfx_bindings(vs_stage.bytecode);
        g.vs_live = true;
        for (const auto& note : result.unsupported)
            info.stubbed_ops.push_back("VS: " + note);
    }
    for (const auto& [slot, tag] : g.vs_sources.textures)
        g.vs_textures[slot] = cached_texture(pm, tag, texture_cache);
    auto load_heap = [&](const TechniqueStage& stage, auto& textures, auto& samplers, bool pixel) {
        for (const auto& write : stage.heap_writes) {
            if (write.external) continue;
            const auto tag = stage.heap_resources.at(write.index);
            if (tag.is_none()) throw std::runtime_error(std::format("{}: unresolved material heap resource {}", tech.tag.str(), write.index));
            if (write.kind == TfxHeapKind::Sampler) samplers[write.reg] = load_sampler(pm, tag);
            else {
                auto tx = cached_texture(pm, tag, texture_cache);
                if (pixel) info.textures.push_back({write.index, tag, tx->dxgi_format, tx->width, tx->height, tx->mip_count, {}});
                textures[write.index] = std::move(tx);
            }
        }
    };
    load_heap(ps_stage, g.ps_heap_textures, g.ps_heap_samplers, true);
    load_heap(vs_stage, g.vs_heap_textures, g.vs_heap_samplers, false);
    // A missing sampler must not silently select an anisotropic or linear preset.
    for (auto [code, samplers] : {std::pair{&g.vs, &g.vs_samplers}, std::pair{&g.ps, &g.ps_samplers}}) {
        if (code->empty()) continue;
        for (const auto& binding : shader_bindings(*code))
            if (binding.type == BindingType::Sampler)
                for (uint32_t reg = binding.lower; reg <= binding.upper; ++reg)
                    if (!samplers->contains(reg))
                        throw std::runtime_error(std::format("{}: missing original sampler s{}", tech.tag.str(), reg));
    }
    return g;
}

// build_group through the map's shared cache: the technique's group is built once and each part
// copies it with its own part fields (the result is the same as build_group's).
PreparedMesh::Group cached_group(PackageManager& pm, const Technique& tech, const StaticMeshPart& part, uint16_t part_index,
                                 uint8_t input_layout, TextureCache& texture_cache,
                                 std::shared_ptr<const std::vector<Scope>> available_scopes, bool validate) {
    PrepareCache* shared = texture_cache.shared;
    if (!shared || tech.tag.is_none() || !available_scopes || available_scopes != shared->scopes)
        return build_group(pm, tech, part, part_index, input_layout, texture_cache, std::move(available_scopes), validate);
    const uint64_t key = uint64_t(tech.tag.value) | (uint64_t(validate) << 32);
    std::shared_future<std::shared_ptr<const PreparedMesh::Group>> result;
    std::promise<std::shared_ptr<const PreparedMesh::Group>> pending;
    {
        std::unique_lock lock(*shared->group_mutex);
        const auto [it, first] = shared->groups.try_emplace(key);
        if (first) it->second = pending.get_future().share();
        else result = it->second;
    }
    std::shared_ptr<const PreparedMesh::Group> group;
    if (result.valid()) {
        group = result.get();  // rethrows the builder's error
    } else {
        try {
            group = std::make_shared<const PreparedMesh::Group>(
                build_group(pm, tech, part, part_index, input_layout, texture_cache, available_scopes, validate));
            pending.set_value(group);
        } catch (...) {
            pending.set_exception(std::current_exception());
            throw;
        }
    }
    PreparedMesh::Group g = *group;
    g.part = part;
    g.input_layout = input_layout;
    g.info.part = part_index;
    g.info.index_count = part.index_count;
    return g;
}

// Grows [lo, hi] by the snorm16 positions (x scale + offset) the part's indices reach.
void grow_bounds(const IndexBuffer& ib, const VertexBuffer& vb0, const StaticMeshPart& part, V3 scale, V3 offset,
                 V3& lo, V3& hi, bool float_positions = false) {
    for (uint32_t i = 0; i < part.index_count; ++i) {
        size_t ii = part.index_start + i;
        if ((ii + 1) * (ib.is_32bit ? 4 : 2) > ib.data.size()) break;
        uint32_t v = ib.is_32bit ? reinterpret_cast<const uint32_t*>(ib.data.data())[ii]
                                 : reinterpret_cast<const uint16_t*>(ib.data.data())[ii];
        if (!ib.is_32bit && v == 0xFFFF) continue;
        if ((size_t(v) + 1) * vb0.stride > vb0.data.size()) continue;
        const uint8_t* p = vb0.data.data() + size_t(v) * vb0.stride;
        V3 q{snorm16(p) * scale.x + offset.x, snorm16(p + 2) * scale.y + offset.y, snorm16(p + 4) * scale.z + offset.z};
        if (float_positions) std::memcpy(&q, p, 12);  // already unpacked
        lo = {std::min(lo.x, q.x), std::min(lo.y, q.y), std::min(lo.z, q.z)};
        hi = {std::max(hi.x, q.x), std::max(hi.y, q.y), std::max(hi.z, q.z)};
    }
}

int32_t quant_snorm(float v, int bits) {
    const int32_t denom = 1 << (bits - 1);
    v = std::clamp(v, -1.0f, 0.999999f);
    return std::clamp(int32_t(std::lround(v * float(denom))), -denom, denom - 1);
}
std::pair<float, float> oct_encode(V3 v) {
    const float sum = std::fabs(v.x) + std::fabs(v.y) + std::fabs(v.z);
    if (sum <= 1e-12f) return {0.0f, 0.0f};
    float x = v.x / sum, y = v.y / sum;
    if (v.z / sum < 0) {
        const float ox = x;
        x = (1 - std::fabs(y)) * (x >= 0 ? 1.0f : -1.0f);
        y = (1 - std::fabs(ox)) * (y >= 0 ? 1.0f : -1.0f);
    }
    return {x, y};
}
float s16(const uint8_t* p) { return float(*reinterpret_cast<const int16_t*>(p)) / 32767.0f; }

// One vertex in the layout the game's compute skinning writes: `p` is the packed position
// ((position - offset) / range, in [-1, 1]); normal and tangent go octahedral.
void pack_skin_vertex(V3 p, V3 normal, V3 tangent, uint32_t* pos, uint32_t* nrm) {
    const int32_t x = quant_snorm(p.x, 21), y = quant_snorm(p.y, 21), z = quant_snorm(p.z, 22);
    pos[0] = (uint32_t(x) & 0x1FFFFF) | ((uint32_t(y) & 0x7FF) << 21);
    pos[1] = ((uint32_t(y) >> 11) & 0x3FF) | ((uint32_t(z) & 0x3FFFFF) << 10);
    auto [nu, nv] = oct_encode(normal);
    auto [tu, tv] = oct_encode(tangent);
    nrm[0] = (uint32_t(quant_snorm(nv, 16)) << 16) | (uint32_t(quant_snorm(nu, 16)) & 0xFFFF);
    nrm[1] = (uint32_t(quant_snorm(tv, 16)) << 16) | (uint32_t(quant_snorm(tu, 16)) & 0xFFFF);
}

// Map actors share immutable placement records. Preview objects use a pose-specific range.
float skin_pack_range(V3 scale, bool world) {
    if (world) return std::max({2048.f, 2 * std::abs(scale.x), 2 * std::abs(scale.y), 2 * std::abs(scale.z)});
    return preview_skin_range({}, {scale.x, scale.y, scale.z});
}

// The bind pose in the layout the game's compute skinning writes (24-byte layout-7 vertices).
bool pack_skin_streams(const VertexBuffer& vb0, V3 scale, float range, std::vector<uint32_t>& pos,
                       std::vector<uint32_t>& nrm) {
    if (vb0.stride != 24 || range <= 1e-8f || vb0.data.size() % 24) return false;
    const size_t n = vb0.data.size() / 24;
    pos.resize(n * 2);
    nrm.resize(n * 2);
    for (size_t i = 0; i < n; ++i) {
        const uint8_t* v = vb0.data.data() + i * 24;
        pack_skin_vertex({s16(v) * scale.x / range, s16(v + 2) * scale.y / range, s16(v + 4) * scale.z / range},
                         {s16(v + 8), s16(v + 10), s16(v + 12)}, {s16(v + 16), s16(v + 18), s16(v + 20)}, &pos[i * 2], &nrm[i * 2]);
    }
    return true;
}

// Dynamic model stages with a connected draw pass.
constexpr uint8_t kDrawnStages[] = {0, kStageDecal, kStageTransparent, kStageDistortion};
class UnsupportedMeshPart : public std::runtime_error {
public:
    using std::runtime_error::runtime_error;
};

bool vs_reads_typed_buffers(std::span<const uint8_t> vs) {
    for (const auto& b : shader_bindings(vs))
        if (b.type == BindingType::Srv && (b.kind == BindingKind::TypedBuffer || b.kind == BindingKind::RawBuffer) &&
            b.lower >= 2 && b.lower <= 4)
            return true;
    return false;
}

} // namespace

PreparedMesh prepare_dynamic_model(PackageManager& pm, TagHash tag, const DynamicModelMaterials* materials,
                                   int permutation, const ChannelValues* channels, PrepareCache* cache,
                                   const RegionPermutations* regions, std::span<const std::pair<uint32_t, uint32_t>> spawn_tags) {
    PreparedMesh out;
    if (cache) {
        std::lock_guard lk(*cache->mutex);
        if (!cache->ready) {
            PreparedMesh first;
            prepare_material_inputs(pm, first, nullptr);
            cache->global_channels = std::move(first.global_channels);
            cache->scopes = std::move(first.scopes);
            cache->ready = true;
        }
        if (channels) out.channel_overrides = *channels;
        out.global_channels = cache->global_channels;
        out.scopes = cache->scopes;
    } else {
        prepare_material_inputs(pm, out, channels);
    }
    out.tag = tag;
    out.dynamic = true;
    out.direct_tfx = uses_direct_tfx(pm);
    TextureCache texture_cache;
    texture_cache.shared = cache;
    uint32_t perm = 0;
    if (materials) {
        out.channel_defaults = materials->object_defaults;
        out.exfil_device = materials->exfil_device;
        perm = permutation < 0 ? materials->default_permutation : uint32_t(permutation);
        out.component = materials->component;
        out.permutation = perm;
        out.permutation_count = materials->permutation_count;
    }
    if (tag == AssetTag{0x80B0CD84, 0x80B3AAA1}.in(pm)) out.channel_defaults[0x3969B148] = {0, 0, 0, 0};
    std::optional<RegionPermutations> turret_mount;
    if (tag == AssetTag{0x80A4A511, 0x80A621F2}.in(pm) && !regions && materials) {
        // The standard UESC turret's selector has separate mutually exclusive mounts.
        // The map node's mount state is unresolved, so preview its authored "default" row.
        constexpr std::pair<uint32_t, uint32_t> tags[]{{0x26170C92u, 0xD7635D2Au}, {0x2229FB38u, 0x2EA8FB98u}};
        turret_mount = entity_region_permutations(pm, AssetTag{0x80A4A6B2, 0x80A62444}.in(pm), tags);
        if (turret_mount) regions = &*turret_mount;
    }
    DynamicModel model = load_dynamic_model(pm, tag);
    if (materials && permutation < 0 && !regions && spawn_tags.empty() && (!cache || !cache->map_geometry)) {
        std::set<uint16_t> required;
        for (const auto& mesh : model.meshes)
            for (uint8_t stage : kDrawnStages)
                for (size_t k = mesh.part_range[stage]; k < mesh.part_range[stage + 1] && k < mesh.parts.size(); ++k) {
                    const auto& p = mesh.parts[k];
                    if (p.technique.is_none() && p.variant_shader_index < materials->technique_map.size())
                        required.insert(p.variant_shader_index);
                }
        perm = out.permutation = preview_material_permutation(*materials, required);
        out.inferred_material_row = perm != materials->default_permutation;
        if (out.inferred_material_row)
            out.notes.push_back(std::format("preview material row {} (default {} has missing techniques)", perm, materials->default_permutation));
    }
    std::optional<DecoratorGroup> decorator;
    if (materials && !materials->decorator_group.is_none() && out.direct_tfx && (!cache || !cache->map_geometry) &&
        std::ranges::all_of(model.meshes, [](const auto& mesh) {
            return mesh.vertex1.is_none() && mesh.input_layout[0] == 26;
        })) {
        decorator = load_decorator_group(pm, materials->decorator_group);
        if (decorator->model != tag) throw std::runtime_error("Decorator owner mismatch");
    }
    RegionPermutations preview;
    if (!regions && materials && !materials->part_tags.empty() && (!cache || !cache->map_geometry)) {
        preview = preview_regions(*materials, model);
        regions = &preview;
    }
    TagHash curtain;
    if (uses_direct_tfx(pm)) {
        switch (tag.value) {
        case 0x80A5F8B2u: case 0x80BB48B1u: curtain = TagHash(0x80A5F8A8u); break;
        case 0x80BB6055u: curtain = TagHash(0x80BB604Cu); break;
        case 0x80A5EA85u: case 0x80BB27E0u: curtain = TagHash(0x80A5EA7Cu); break;
        case 0x80A5EE14u: case 0x80BB48A4u: curtain = TagHash(0x80A5EE0Bu); break;
        case 0x80A5EC69u: curtain = TagHash(0x80A5EC60u); break;
        }
    } else {
        switch (tag.value) {
        case 0x80AC9159u: case 0x80ACBD3Du: curtain = TagHash(0x80AC940Bu); break;
        case 0x80AC9043u: curtain = TagHash(0x80AC8677u); break;
        case 0x80A44CE9u: case 0x80A440ADu: curtain = TagHash(0x80A45C99u); break;
        case 0x80A453D5u: case 0x80ACBC5Fu: curtain = TagHash(0x80A451A9u); break;
        case 0x80A453B4u: curtain = TagHash(0x80A45D75u); break;
        }
    }
    if (!curtain.is_none()) {
        auto skeleton = load_skeleton(pm, curtain);
        if (model.bone_count > 0 && model.bone_count <= skeleton.size())
            out.curtain_skeleton = std::make_shared<Skeleton>(std::move(skeleton));
    }
    out.bone_count = model.bone_count;
    const V3 scale{model.model_scale[0], model.model_scale[1], model.model_scale[2]};
    const V3 offset{model.model_offset[0], model.model_offset[1], model.model_offset[2]};
    V3 lo{1e30f, 1e30f, 1e30f}, hi{-1e30f, -1e30f, -1e30f};
    uint8_t lod = 0xFF;
    bool has_gbuffer_parts = false;
    for (size_t mi = 0; mi < model.meshes.size(); ++mi) {
        const DynamicMesh& mesh = model.meshes[mi];
        bool any_stage = false;
        for (uint8_t st : kDrawnStages) any_stage |= mesh.part_range[st] < std::min<size_t>(mesh.part_range[st + 1], mesh.parts.size());
        if (!any_stage) continue;
        has_gbuffer_parts = true;
        PreparedMesh::Buffers bufs;
        std::optional<size_t> preview_part;
        try {
            bufs.ib = load_index_buffer(pm, mesh.index);
            bufs.vb0 = load_vertex_buffer(pm, mesh.vertex0);
            if (!mesh.vertex1.is_none()) bufs.vb1 = load_vertex_buffer(pm, mesh.vertex1);
            if (decorator) {
                // Preview a bounded sample from one real placement cluster. Each range
                // references a different source part, not a stack of interchangeable draws.
                const auto& d = *decorator;
                const auto& ranges = d.cluster_offsets;
                std::vector<bool> drawable(d.part_offsets.size());
                for (size_t p = mesh.part_range[0]; p < std::min<size_t>(mesh.part_range[1], mesh.parts.size()); ++p) {
                    const auto& part = mesh.parts[p];
                    if (part.index_count && part.external_identifier < drawable.size())
                        drawable[part.external_identifier] = true;
                }
                for (size_t k = 1; k < ranges.size(); ++k) {
                    const auto first = ranges[k - 1];
                    if (first == ranges[k]) continue;
                    const auto end = std::upper_bound(d.part_offsets.begin(), d.part_offsets.end(), first);
                    if (end == d.part_offsets.end() || ranges[k] > *end) continue;
                    const size_t id = size_t(end - d.part_offsets.begin() - 1);
                    const auto count = std::min(64u, ranges[k] - first);
                    // Keep source order for equally populated ranges.
                    if (!drawable[id] || count <= bufs.vb1.data.size() / 16) continue;
                    preview_part = id;
                    bufs.vb1.stride = 16;
                    auto begin = d.instances.data.begin() + size_t(first) * 16;
                    bufs.vb1.data.assign(begin, begin + count * 16);
                }
                if (!preview_part) throw std::runtime_error("No usable decorator cluster");
                out.decorator_decode = d.decode;
            }
            if (!mesh.color.is_none()) {
                try {
                    bufs.color = load_vertex_buffer(pm, mesh.color).data;
                } catch (...) {
                }
            }
        } catch (const std::exception& ex) {
            out.notes.push_back(std::format("mesh {}: buffers: {}", mi, ex.what()));
            continue;
        }
        // Float-position meshes (input layout 13, 48-byte vertices: position, normal, tangent as
        // float4; the UESC ghost's cape 80A4A8A6, docs/PROGRESS.md 3.85): the floats are in the
        // model's packed space like snorm16 positions (the model header's bounds are float * scale
        // + offset), but their vertex shader (80A4B8A0) applies only the object matrix, so they are
        // unpacked here. Weights (+0x08) are four UNORM8 weights then four skeleton bone indices.
        bufs.float_positions = bufs.vb0.stride == 48 &&
            std::ranges::any_of(kDrawnStages, [&](uint8_t st) { return mesh.input_layout[st] == 13; });
        if (bufs.float_positions) {
            const size_t count = bufs.vb0.data.size() / 48;
            for (size_t v = 0; v < count; ++v) {
                float p[3];
                std::memcpy(p, bufs.vb0.data.data() + v * 48, 12);
                p[0] = p[0] * scale.x + offset.x, p[1] = p[1] * scale.y + offset.y, p[2] = p[2] * scale.z + offset.z;
                std::memcpy(bufs.vb0.data.data() + v * 48, p, 12);
            }
            bufs.vb0.data_tag = TagHash();  // no longer the package bytes
            if (!mesh.weights.is_none()) {
                try {
                    const VertexBuffer w = load_vertex_buffer(pm, mesh.weights);
                    if (w.stride != 8 || w.data.size() < count * 8) throw std::runtime_error(std::format("stride {}, {} bytes", w.stride, w.data.size()));
                    bufs.skin.bones.resize(count);
                    bufs.skin.weights.resize(count);
                    for (size_t v = 0; v < count; ++v) {
                        for (int k = 0; k < 4; ++k) {
                            const uint8_t weight = w.data[v * 8 + k], bone = w.data[v * 8 + 4 + k];
                            bufs.skin.weights[v][k] = weight / 255.0f;
                            bufs.skin.bones[v][k] = weight ? bone : 0;
                            if (weight) bufs.skin.max_bone = std::max<uint32_t>(bufs.skin.max_bone, bone);
                        }
                    }
                } catch (const std::exception& ex) {
                    out.notes.push_back(std::format("mesh {}: float vertex weights: {}", mi, ex.what()));
                    bufs.skin = {};
                }
            }
        }
        const bool packed = !bufs.float_positions &&
            !mesh.skinning.is_none() && pack_skin_streams(bufs.vb0, scale, skin_pack_range(scale, cache && cache->map_geometry), bufs.skin_pos, bufs.skin_normal);
        if (packed) {
            try {
                bufs.skin = decode_skin_weights(bufs.vb0, load_vertex_buffer(pm, mesh.skinning));
            } catch (const std::exception& ex) {
                out.notes.push_back(std::format("mesh {}: skin weights: {}", mi, ex.what()));
            }
        }
        const uint32_t set = uint32_t(out.buffers.size());
        bool used = false;
        // Which parts of the mesh make the intact model (docs/PROGRESS.md 3.80; 推定):
        // - Role 3 with mask 0xF: detail parts every LOD shares (the UESC robots' sensor module,
        //   heels, face indicator), drawn with the highest regular LOD. They were once taken for a
        //   separate auxiliary representation.
        // - Flags 8: decals laid on the body (lettering and numbers, 80A4B903 / 80A4B912 / 80A4B64E),
        //   drawn. They were once taken for a fragmented shell.
        // - The face indicator (80A4B5C4 / 80A968B3, 3.77): of a technique with parts flagged 0x380
        //   (the inner shapes), the parts without the flag (the panel's square) are not drawn. In game
        //   only the inner shape is seen (user observation, 2026-11-22).
        // - Alternates: parts of one stage with the same material, the same bind-pose bounds and
        //   nearly the same index count are one piece's alternates (colour variants such as the
        //   recruit's blue / red neck, or the same triangles under another external identifier).
        //   Only the lowest external identifier is drawn; how the game picks one is not decoded.
        // - Region permutations (3.92): with the spawned character's permutations known, a part whose
        //   group (external identifier) names other permutations of its region is not drawn (the
        //   UESC assault's wide shield is the boss's; elite and miniboss carry the narrow one).
        std::vector<char> hidden(mesh.parts.size(), 0);
        if (regions && materials)
            for (size_t k = 0; k < mesh.parts.size(); ++k)
                if (const uint16_t g = mesh.parts[k].external_identifier;
                    g < materials->part_tags.size() && !part_group_visible(materials->part_tags[g], *regions)) {
                    hidden[k] = 1;
                    ++out.region_hidden_parts;
                }
        std::array<uint8_t, kRenderStageCount> highest_lod{};
        for (uint8_t stage : kDrawnStages) {
            const size_t first = mesh.part_range[stage], last = std::min<size_t>(mesh.part_range[stage + 1], mesh.parts.size());
            uint8_t available = 0;
            for (size_t k = first; k < last; ++k)
                if (!hidden[k] && mesh.parts[k].index_count) available |= mesh.parts[k].lod_category;
            highest_lod[stage] = uint8_t(available & -int(available));
        }
        {
            const bool map_geometry = cache && cache->map_geometry;
            const size_t index_width = bufs.ib.is_32bit ? 4 : 2;
            const size_t index_count = bufs.ib.data.size() / index_width;
            const auto identical_indices = [&](const DynamicMeshPart& a, const DynamicMeshPart& b) {
                if (!a.index_count || a.primitive_type != b.primitive_type || a.flags != b.flags || a.index_count != b.index_count ||
                    size_t(a.index_start) + a.index_count > index_count ||
                    size_t(b.index_start) + b.index_count > index_count) return false;
                const auto* x = bufs.ib.data.data() + size_t(a.index_start) * index_width;
                const auto* y = bufs.ib.data.data() + size_t(b.index_start) * index_width;
                if (!std::memcmp(x, y, size_t(a.index_count) * index_width)) return true;
                // Variant meshes duplicate vertices for different UVs. Require the same winding,
                // strip cuts and skin at every corner, not just similar bounding boxes.
                if (a.external_identifier == b.external_identifier) return false;
                const auto& vb = bufs.vb0;
                const size_t bytes = bufs.float_positions ? 12 : 6;
                if (vb.stride < bytes) return false;
                for (size_t i = 0; i < a.index_count; ++i) {
                    uint32_t u = 0, v = 0;
                    std::memcpy(&u, x + i * index_width, index_width);
                    std::memcpy(&v, y + i * index_width, index_width);
                    if (u == v) continue;
                    const auto last = std::max(u, v);
                    if (last == (index_width == 2 ? 0xffffu : UINT32_MAX) || last >= vb.data.size() / vb.stride ||
                        std::memcmp(vb.data.data() + size_t(u) * vb.stride, vb.data.data() + size_t(v) * vb.stride, bytes)) return false;
                    const auto& skin = bufs.skin;
                    if (!skin.bones.empty() && (last >= skin.bones.size() || last >= skin.weights.size() ||
                        skin.bones[u] != skin.bones[v] || skin.weights[u] != skin.weights[v])) return false;
                }
                return true;
            };
            auto bounds = [&](const DynamicMeshPart& part) {
                std::array<float, 6> bb{1e9f, 1e9f, 1e9f, -1e9f, -1e9f, -1e9f};
                const size_t nidx = bufs.ib.data.size() / (bufs.ib.is_32bit ? 4 : 2);
                for (size_t k = part.index_start; k < size_t(part.index_start) + part.index_count && k < nidx; ++k) {
                    uint32_t v = 0;
                    if (bufs.ib.is_32bit) std::memcpy(&v, bufs.ib.data.data() + k * 4, 4);
                    else { uint16_t v16; std::memcpy(&v16, bufs.ib.data.data() + k * 2, 2); v = v16 == 0xFFFF ? 0xFFFFFFFFu : v16; }
                    if (v == 0xFFFFFFFFu || size_t(v + 1) * bufs.vb0.stride > bufs.vb0.data.size()) continue;
                    for (size_t c = 0; c < 3; ++c) {
                        float q;
                        if (bufs.float_positions) {  // back to packed units
                            std::memcpy(&q, bufs.vb0.data.data() + size_t(v) * 48 + 4 * c, 4);
                            const float o3[3]{offset.x, offset.y, offset.z}, s3[3]{scale.x, scale.y, scale.z};
                            q = (q - o3[c]) / s3[c] * 32767.0f;
                        } else {
                            int16_t s;
                            std::memcpy(&s, bufs.vb0.data.data() + size_t(v) * bufs.vb0.stride + 2 * c, 2);
                            q = s;
                        }
                        bb[c] = std::min(bb[c], float(q));
                        bb[c + 3] = std::max(bb[c + 3], float(q));
                    }
                }
                return bb;
            };
            for (uint8_t stage : kDrawnStages) {
                const size_t first = mesh.part_range[stage], last = std::min<size_t>(mesh.part_range[stage + 1], mesh.parts.size());
                std::set<uint32_t> glyph_techniques;
                for (size_t k = first; k < last; ++k)
                    if (mesh.parts[k].flags & 0x380) glyph_techniques.insert(mesh.parts[k].technique.value);
                std::vector<std::pair<size_t, std::array<float, 6>>> seen;
                for (size_t k = first; k < last; ++k) {
                    const auto& part = mesh.parts[k];
                    if (hidden[k]) continue;
                    if (!map_geometry && highest_lod[stage] && !(part.lod_category & highest_lod[stage])) continue;
                    if (glyph_techniques.contains(part.technique.value) && !(part.flags & 0x380)) {
                        hidden[k] = 1;
                        continue;
                    }
                    const auto bb = map_geometry ? bounds(part) : std::array<float, 6>{};
                    for (auto& [j, other_bb] : seen) {
                        const auto& other = mesh.parts[j];
                        if (other.technique != part.technique || other.variant_shader_index != part.variant_shader_index ||
                            (other.lod_category & part.lod_category) == 0)
                            continue;
                        if (map_geometry) {
                            const uint32_t n = std::max(part.index_count, other.index_count);
                            if (n - std::min(part.index_count, other.index_count) > n / 20 + 2) continue;
                            bool same = true;
                            for (size_t c = 0; c < 6; ++c) same = same && std::abs(bb[c] - other_bb[c]) <= 64.0f;
                            if (!same) continue;
                        } else if (!identical_indices(part, other)) {
                            continue;
                        }
                        // Keep the lowest external identifier (the regular role first).
                        const bool part_first = std::pair(part.lod_role != 1, part.external_identifier) < std::pair(other.lod_role != 1, other.external_identifier);
                        hidden[part_first ? j : k] = 1;
                        if (part_first) j = k, other_bb = bb;
                        out.inferred_dynamic_lod = true;
                        break;
                    }
                    if (!hidden[k] && std::ranges::none_of(seen, [&](const auto& e) { return e.first == k; })) seen.push_back({k, bb});
                }
            }
        }
        for (uint8_t stage : kDrawnStages) {
            const size_t first = mesh.part_range[stage], last = std::min<size_t>(mesh.part_range[stage + 1], mesh.parts.size());
            {
                const uint8_t highest = highest_lod[stage];
                for (size_t k = first; k < last; ++k) {
                    const DynamicMeshPart& dp = mesh.parts[k];
                    if (highest && !(dp.lod_category & highest)) continue;
                    if (hidden[k] || (preview_part && dp.external_identifier != *preview_part)) continue;
                    // The entity's material variant wins over the part's own technique (goriath binds both,
                    // the variant last).
                    TagHash tech = materials ? materials->technique(dp.variant_shader_index, perm, spawn_tags) : TagHash();
                    if (tech.is_none()) tech = dp.technique;
                    if (tech.is_none()) {
                        if (dp.variant_shader_index != 0xFFFF)
                            out.notes.push_back(std::format("mesh {} part {}: material variant {} needs the entity component", mi, k,
                                                            dp.variant_shader_index));
                        continue;
                    }
                    if (dp.primitive_type != 3 && dp.primitive_type != 5) continue;
                    StaticMeshPart part{dp.index_start, dp.index_count, uint8_t(mi), dp.lod_category, dp.primitive_type};
                    try {
                        Technique t = load_technique(pm, tech);
                        if (t.stage(ShaderStage::Vertex).shader.is_none() || t.stage(ShaderStage::Pixel).shader.is_none()) continue;
                        PreparedMesh::Group g = build_group(pm, t, part, uint16_t(k), mesh.input_layout[stage], texture_cache, out.scopes, true);
                        g.stage = stage;
                        g.armour_marking = stage == 0 && (dp.flags & 8) &&
                            g.ps_material.shader == AssetTag{0x80A4ACE1, 0x80A621A5}.in(out.direct_tfx);
                        if (stage == 0 && g.blend > 1) {
                            const auto outputs = shader_outputs(g.ps);
                            uint32_t targets = 0;
                            for (const auto& output : outputs)
                                if (_stricmp(output.semantic.c_str(), "SV_Target") == 0 && !output.never_written && output.index < 8)
                                    targets |= 1u << output.index;
                            // HDR colour and motion layout. The G-buffer has no slot 4.
                            if (targets == 0x11) {
                                g.stage = kStageTransparent;
                                out.inferred_transparent_stage = true;
                            }
                        }
                        if (vs_reads_typed_buffers(g.vs) && !packed) {
                            out.notes.push_back(std::format("mesh {} part {}: skinning shader, but no 24-byte vertex stream to pack", mi, k));
                            continue;
                        }
                        g.buffers = set;
                        grow_bounds(bufs.ib, bufs.vb0, part, scale, offset, lo, hi, bufs.float_positions);
                        const auto detail = dp.lod_category ? uint8_t(std::countr_zero(dp.lod_category)) : uint8_t(0);
                        lod = std::min(lod, detail);
                        out.groups.push_back(std::move(g));
                        used = true;
                    } catch (const std::exception& ex) {
                        out.notes.push_back(std::format("mesh {} part {}: {}", mi, k, ex.what()));
                    }
                }
            }
        }
        if (used) out.buffers.push_back(std::move(bufs));
    }
    if (out.groups.empty() && !has_gbuffer_parts) {
        out.no_drawable = true;
        std::set<size_t> authored_stages;
        for (const auto& mesh : model.meshes)
            for (size_t stage = 0; stage + 1 < mesh.part_range.size(); ++stage)
                if (mesh.part_range[stage] < std::min<size_t>(mesh.part_range[stage + 1], mesh.parts.size()))
                    authored_stages.insert(stage);
        std::string stages;
        for (const auto stage : authored_stages) stages += std::format("{}{}", stages.empty() ? "" : ", ", stage);
        out.notes.push_back(stages.empty() ? "描画用パーツなし" : std::format("専用レンダーステージ {} のみ", stages));
        return out;
    }
    if (out.groups.empty())
        throw std::runtime_error(out.notes.empty() ? "dynamic model has no G-buffer or transparent parts (only FX / shadow / other stages)"
                                                   : out.notes.front());
    out.lod = lod;
    out.center = (lo + hi) * 0.5f;
    out.radius = std::max(0.01f, std::sqrt(dot(hi - lo, hi - lo)) * 0.5f);

    if (out.decorator_decode) {
        const auto& decode = *out.decorator_decode;
        const auto radius = out.radius;
        lo = {1e30f, 1e30f, 1e30f};
        hi = {-1e30f, -1e30f, -1e30f};
        for (const auto& b : out.buffers) {
            for (size_t i = 0; i + 16 <= b.vb1.data.size(); i += 16) {
                int16_t packed[4];
                std::memcpy(packed, b.vb1.data.data() + i, sizeof(packed));
                auto value = [&](size_t a) { return std::max(-1.f, packed[a] / 32767.f) * decode[0][a] + decode[1][a]; };
                const V3 p{value(0), value(1), value(2)};
                const float r = radius * std::abs(value(3));
                lo = {std::min(lo.x, p.x-r), std::min(lo.y, p.y-r), std::min(lo.z, p.z-r)};
                hi = {std::max(hi.x, p.x+r), std::max(hi.y, p.y+r), std::max(hi.z, p.z+r)};
            }
        }
        out.center = (lo + hi) * 0.5f;
        out.radius = std::max(0.01f, std::sqrt(dot(hi - lo, hi - lo)) * 0.5f);
    }
    auto& cb = out.model_cb;
    cb[0] = {1, 0, 0, 0};
    cb[1] = {0, 1, 0, 0};
    cb[2] = {0, 0, 1, 0};
    cb[3] = {0, 0, 0, 1};
    cb[4] = {model.model_scale[0], model.model_scale[1], model.model_scale[2], model.model_scale[3]};
    cb[5] = {model.model_offset[0], model.model_offset[1], model.model_offset[2], model.model_offset[3]};
    cb[6] = {model.texcoord_scale[0], model.texcoord_scale[1], model.texcoord_offset[0], model.texcoord_offset[1]};
    // Dynamic SH / AO must come from the real object lighting scope, never a guessed 0.8.
    // c8-c11 previous placement (identity before placement), c12/c13 packed-position offset + 1D scale, c15-c18 identity.
    cb[8] = {1, 0, 0, 0}; cb[9] = {0, 1, 0, 0}; cb[10] = {0, 0, 1, 0}; cb[11] = {0, 0, 0, 1};
    cb[12] = cb[13] = {offset.x, offset.y, offset.z, skin_pack_range(scale, cache && cache->map_geometry)};
    cb[15] = {1, 0, 0, 0}; cb[16] = {0, 1, 0, 0}; cb[17] = {0, 0, 1, 0}; cb[18] = {0, 0, 0, 1};
    return out;
}

namespace {
void prepare_distance_field_preview(PreparedMesh& mesh) {
    // These original shaders shape the proxy mesh with two smoothly joined spheres.
    const auto group = std::ranges::find_if(mesh.groups, [](const PreparedMesh::Group& g) {
        return g.vs_material.shader.value == 0x80A438CC && g.ps_material.shader.value == 0x80A438CF;
    });
    if (group == mesh.groups.end()) return;

    ExternStore inputs;
    inputs.set(ext::Frame, 0x00, 0.0f);
    const float4 origin{0, 0, 0, 1};
    const ChannelContext channels{&mesh.channel_overrides, nullptr, &mesh.channel_defaults, &inputs, &origin};
    auto cb = group->vs_cb0;
    run_tfx(group->vs_material.bytecode, group->vs_material.constants, cb, with_channels(inputs.environment(), channels, true));
    const auto xyz = [](const float4& v) { return V3{v[0], v[1], v[2]}; };
    const V3 a = xyz(cb[3]), b = xyz(cb[5]);
    // Signed distance is depressed by at most one quarter of the smooth-union
    // width plus the magnitude of the sampled noise. The hit threshold is .01.
    const float margin = std::abs(cb[6][0]) * 0.25f + std::abs(cb[9][0]) + 0.01f;
    const V3 separation = b - a;
    const float distance = std::sqrt(dot(separation, separation));
    const float ra = cb[2][0], rb = cb[4][0];
    const float along = distance > 0 ? std::clamp(0.5f + (rb - ra) / (2 * distance), 0.0f, 1.0f) : 0.0f;
    const float scale = cb[1][0];
    const float extent = scale * (std::max(ra + along * distance, rb + (1 - along) * distance) + margin);
    const V3 center = xyz(cb[0]) + (a + separation * along) * scale;
    if (std::isfinite(extent) && extent > mesh.radius && std::isfinite(dot(center, center))) {
        mesh.center = center;
        mesh.radius = extent;
    }
    // The effect's activation is supplied at run time. Start the standalone preview
    // before dissolve, preserving authored defaults and explicit overrides.
    mesh.channel_defaults.try_emplace(0xFC4AD52C, float4{});
    mesh.distance_field_preview = true;
}
}  // namespace

PreparedMesh prepare_entity_preview(PackageManager& pm, TagHash model,
                                    const std::unordered_map<uint32_t, DynamicModelMaterials>& materials,
                                    const ModelAssemblyIndex& assemblies, int permutation,
                                    const ChannelValues* channels, PrepareCache* cache, const RegionPermutations* regions,
                                    std::span<const std::pair<uint32_t, uint32_t>> spawn_tags) {
    auto prepare = [&](TagHash tag, int variant) {
        const auto it = materials.find(tag.value);
        auto mesh = prepare_dynamic_model(pm, tag, it == materials.end() ? nullptr : &it->second, variant, channels, cache, regions, spawn_tags);
        prepare_distance_field_preview(mesh);
        return mesh;
    };
    auto result = prepare(model, permutation);
    const auto assembly = assemblies.find(model.value);
    if (assembly == assemblies.end() || result.no_drawable) return result;
    result.assembly_root = assembly->second.front();
    for (TagHash tag : assembly->second) {
        if (tag == model) continue;
        try {
            auto part = prepare(tag, -1);
            if (part.no_drawable) {
                result.notes.push_back(std::format("{}: {}", tag.str(), part.notes.front()));
                continue;
            }
            result.attachments.push_back(std::move(part));
        } catch (const std::exception& ex) {
            result.notes.push_back(std::format("{}: {}", tag.str(), ex.what()));
        }
    }
    return result;
}

std::vector<ModelSkinPose> PreviewAnimation::poses(const AnimationClip& clip, float frame, TagHash equipment_model) const {
    std::vector<ModelSkinPose> result;
    result.reserve(followers.size() + animated_parts.size() + 2);
    result.push_back({model, {}, {}});
    auto& source = result.front().bones;
    pose_skeleton(skeleton, rig, clip, frame, source);
    std::optional<ModelSkinPose> held;
    if (auto e = std::ranges::find_if(equipment, [&](const Equipment& item) {
            return item.source_clip == clip.tag && (equipment_model.is_none() || equipment_model == item.model);
        }); e != equipment.end()) {
        const auto socket = *equipment_socket;
        const auto wrist = *equipment_wrist;
        std::vector<BoneTransform> sampled = rig.default_pose;
        sample_clip(clip, frame, sampled);
        // Convert the recorded socket to the recorded wrist's local space, then apply
        // it to the preview wrist. This preserves the grip under rotation and scale too.
        const auto placement = source[rig.skeleton_bone[wrist]] * inverse(sampled[wrist]) * sampled[socket];
        held.emplace(ModelSkinPose{e->model, {}, placement});
        pose_skeleton(e->skeleton, e->rig, e->clip, frame, held->bones, true);
        for (size_t b = 0; b < held->bones.size(); ++b) held->bones[b] = held->bones[b] * e->skeleton.inverse_bind[b];
    }
    for (size_t b = 0; b < source.size(); ++b) source[b] = source[b] * skeleton.inverse_bind[b];
    for (const auto& follower : followers) {
        ModelSkinPose part{follower.model, {}, {}};
        for (int32_t b : follower.bone_map)
            part.bones.push_back(b < 0 ? BoneTransform{} : result.front().bones[size_t(b)]);
        result.push_back(std::move(part));
    }
    for (const auto& part : animated_parts) {
        const auto found = part.clips.find(clip.tag);
        if (found == part.clips.end()) continue;
        ModelSkinPose pose{part.model, {}, {}};
        pose_skeleton(part.skeleton, part.rig, found->second, frame, pose.bones, true);
        for (size_t b = 0; b < pose.bones.size(); ++b)
            pose.bones[b] = pose.bones[b] * part.skeleton.inverse_bind[b];
        result.push_back(std::move(pose));
    }
    if (held) result.push_back(std::move(*held));
    return result;
}

namespace {
bool paired_equipment_clip(const ClipInfo& source, const ClipInfo& candidate) {
    return source.name_hash && source.name_hash != 0x811C9DC5 && source.frames > 1 &&
           candidate.name_hash == source.name_hash && candidate.frames == source.frames &&
           candidate.tag.pkg_id() == source.tag.pkg_id() && candidate.bones && candidate.bones < source.bones &&
           !candidate.bone_groups.empty();
}

void add_shared_body_clips(PackageManager& pm, const ModelRigIndex& rigs, const AnimationRig& target, const Skeleton& skeleton,
                           std::span<const ClipInfo> clips, std::span<const ClipInfo> related, std::vector<ClipInfo>& result,
                           bool authored_shell = false) {
    // The first humanoid group includes the upper body, weapon socket and fingers. Later groups
    // belong to the specific rig and must not be interpreted using the other skeleton's indices.
    if (target.bone_groups.empty()) return;
    const auto group = target.bone_groups.front();
    // The short 8-node variants share five object-space nodes with the longer
    // family. Only the prefix is transferable. Their trailing tracks differ.
    const bool short_rig = group == AnimationBoneGroup{0x2F2F4C3C, 5} && target.size() == 8;
    if (short_rig ? (!result.empty() || authored_shell) : group.hash != 0xC2D413D4) return;
    if (!group.bones || group.bones > target.size()) return;
    if (related.empty()) related = clips;
    std::vector<ClipInfo> candidates;
    for (const auto& clip : clips) {
        if (clip.bone_groups.empty() || clip.bone_groups.front() != group || clip.bones < group.bones ||
            std::ranges::find(result, clip.tag, &ClipInfo::tag) != result.end()) continue;
        if (short_rig || authored_shell || std::ranges::any_of(related, [&](const ClipInfo& other) { return paired_equipment_clip(clip, other); }))
            candidates.push_back(clip);
    }
    if (candidates.empty()) return;
    std::set<TagHash> tried;
    for (const auto& [tag, binding] : rigs) {
        if (binding.rig.is_none() || !tried.insert(binding.rig).second) continue;
        AnimationRig source;
        try { source = load_animation_rig(pm, binding.rig); }
        catch (const std::exception&) { continue; }
        if (source.size() < group.bones || source.bone_groups.empty() || source.bone_groups.front() != group) continue;
        bool same_nodes = true;
        for (size_t i = 0; i < group.bones; ++i) {
            if (std::memcmp(target.node_layout.data() + i * 72, source.node_layout.data() + i * 72, 4) != 0 ||
                target.object_space[i] != source.object_space[i]) { same_nodes = false; break; }
        }
        if (!same_nodes) continue;
        for (auto& candidate : candidates) {
            if (candidate.shared_bones || candidate.bones != source.size() || candidate.bone_groups != source.bone_groups) continue;
            if (short_rig) {
                // Most clips only animate nodes outside the common group.
                if (candidate.frames < 2) continue;
                try {
                    auto clip = load_animation_clip(pm, candidate.tag);
                    ClipInfo common = candidate;
                    common.shared_bones = uint16_t(group.bones);
                    restrict_preview_clip(clip, common);
                    std::vector<BoneTransform> initial, pose;
                    pose_skeleton(skeleton, target, clip, 0, initial);
                    bool moving = false;
                    for (uint32_t i = 1; i < clip.frame_count && !moving; ++i) {
                        pose_skeleton(skeleton, target, clip, float(i), pose);
                        moving = pose != initial;
                    }
                    if (!moving) continue;
                } catch (const std::exception&) { continue; }
            }
            candidate.shared_bones = uint16_t(group.bones);
            result.push_back(candidate);
        }
    }
}
} // namespace

void restrict_preview_clip(AnimationClip& clip, const ClipInfo& info) {
    if (!info.shared_bones) return;
    const auto outside = [&](const auto& track) { return track.bone >= info.shared_bones; };
    std::erase_if(clip.rotations, outside);
    std::erase_if(clip.translations, outside);
    std::erase_if(clip.scales, outside);
}

std::optional<PreviewAnimation> prepare_preview_animation(PackageManager& pm, const PreparedMesh& mesh,
                                                          const ModelRigIndex& rigs, std::span<const ClipInfo> clips,
                                                          TagHash preferred, std::span<const ClipInfo> related,
                                                          const ModelMotionIndex* motions) {
    struct Part {
        const PreparedMesh* mesh;
        std::optional<Skeleton> skeleton;
        TagHash rig;
        bool inferred = false;
    };
    std::vector<Part> parts;
    auto add = [&](const PreparedMesh& candidate) {
        if (std::ranges::none_of(candidate.buffers, [](const auto& b) { return !b.skin.bones.empty(); })) return;
        Part part{&candidate, {}, {}, false};
        if (const auto found = rigs.find(candidate.tag.value); found != rigs.end()) {
            try {
                part.skeleton = load_skeleton(pm, found->second.skeleton);
                part.rig = found->second.rig;
                part.inferred = found->second.preview_geometry_match;
            } catch (const std::exception&) {
            }
        }
        parts.push_back(std::move(part));
    };
    add(mesh);
    for (const auto& attachment : mesh.attachments) add(attachment);
    // Parts the entity graph does not bind (outfits, bodies and faces picked at run time): the
    // skeleton their bind-pose skin fits (estimate).
    auto fit = [&](Part& part) {
        std::vector<std::array<float, 3>> positions;
        std::vector<std::array<uint16_t, 4>> bones;
        std::vector<std::array<float, 4>> weights;
        const auto& cb = part.mesh->model_cb;
        for (const auto& b : part.mesh->buffers) {
            if (b.skin.bones.empty() || b.vb0.stride < 6 || b.skin.bones.size() * b.vb0.stride > b.vb0.data.size()) continue;
            for (size_t v = 0; v < b.skin.bones.size(); ++v) {
                const uint8_t* p = b.vb0.data.data() + v * b.vb0.stride;
                if (b.float_positions) {
                    std::array<float, 3> q;
                    std::memcpy(q.data(), p, 12);
                    positions.push_back(q);
                    continue;
                }
                positions.push_back({s16(p) * cb[4][0] + cb[5][0], s16(p + 2) * cb[4][1] + cb[5][1], s16(p + 4) * cb[4][2] + cb[5][2]});
            }
            bones.insert(bones.end(), b.skin.bones.begin(), b.skin.bones.end());
            weights.insert(weights.end(), b.skin.weights.begin(), b.skin.weights.end());
        }
        const auto match = fit_skin_to_skeleton(pm, rigs, part.mesh->bone_count, positions, bones, weights, clips);
        if (!match) return;
        part.skeleton = load_skeleton(pm, match->binding.skeleton);
        part.rig = match->binding.rig;
        part.inferred = true;
    };
    auto root = std::ranges::find_if(parts, [&](const Part& p) { return p.mesh->tag == mesh.assembly_root; });
    if (root == parts.end() && parts.size() > 1) root = parts.begin();
    if (root != parts.end()) {
        if (!root->skeleton) {
            std::optional<ModelRig> inferred;
            for (const auto& part : parts) {
                if (!part.skeleton) continue;
                const auto match = find_assembly_rig(pm, rigs, root->mesh->bone_count, *part.skeleton);
                if (!match) continue;
                if (inferred && inferred != match) {
                    inferred.reset();
                    break;
                }
                inferred = match;
            }
            if (inferred) {
                root->skeleton = load_skeleton(pm, inferred->skeleton);
                root->rig = inferred->rig;
                root->inferred = true;
            }
        }
        std::rotate(parts.begin(), root, root + 1);
    }
    for (auto& part : parts)
        if (!part.skeleton) fit(part);
    auto valid_skin = [](const Part& part) {
        return part.skeleton && std::ranges::none_of(part.mesh->buffers, [&](const auto& b) {
            return !b.skin.bones.empty() && b.skin.max_bone >= part.skeleton->size();
        });
    };
    std::optional<PreviewAnimation> result;
    for (const auto& part : parts) {
        if (!preferred.is_none() && part.mesh->tag != preferred) continue;
        if (!valid_skin(part)) continue;
        AnimationRig rig;
        std::vector<ClipInfo> matches;
        bool inferred = part.inferred;
        if (!part.rig.is_none()) {
            try {
                rig = load_animation_rig(pm, part.rig);
                matches = compatible_animation_clips(pm, rigs, rig, clips);
            } catch (const std::exception&) {
                rig = {};
            }
        }
        if (matches.empty() && !clips.empty()) {
            if (!related.empty() && !rig.component.is_none() &&
                !compatible_animation_clips(pm, rigs, rig, related).empty()) continue;
            // Duplicated skeletons may be assigned different animation banks. Resolve only
            // a unique playable layout on exactly the same named bind hierarchy.
            std::set<std::pair<TagHash, TagHash>> tested;
            std::optional<AnimationRig> alternative;
            std::vector<ClipInfo> playable;
            for (const auto& [id, candidate] : rigs) {
                if (candidate.rig.is_none() || candidate.rig == part.rig ||
                    !tested.emplace(candidate.skeleton, candidate.rig).second) continue;
                try {
                    const auto sk = load_skeleton(pm, candidate.skeleton);
                    if (sk.hashes != part.skeleton->hashes || sk.parents != part.skeleton->parents ||
                        sk.bind != part.skeleton->bind || sk.inverse_bind != part.skeleton->inverse_bind) continue;
                    auto other = load_animation_rig(pm, candidate.rig);
                    auto list = compatible_animation_clips(pm, rigs, other, clips);
                    if (list.empty()) continue;
                    if (alternative && (alternative->node_layout != other.node_layout ||
                        alternative->skeleton_bone != other.skeleton_bone || alternative->default_pose != other.default_pose ||
                        alternative->bone_groups != other.bone_groups)) {
                        alternative.reset();
                        break;
                    }
                    if (!alternative || candidate.rig < alternative->component) {
                        alternative = std::move(other);
                        playable = std::move(list);
                    }
                } catch (const std::exception&) {}
            }
            if (alternative) {
                rig = std::move(*alternative);
                matches = std::move(playable);
                inferred = true;
            }
        }
        if (!rig.size()) continue;
        bool authored_clips = false;
        if (motions) {
            const auto owned = motions->find(part.mesh->tag.value);
            if (owned != motions->end()) {
                auto in_bank = [&](const ClipInfo& clip) { return std::ranges::binary_search(owned->second.clips, clip.tag); };
                auto is_own_rig = [&](const ClipInfo& clip) {
                    return clip.bones == rig.size() && !clip.bone_groups.empty() && clip.bone_groups == rig.bone_groups;
                };
                authored_clips = std::ranges::any_of(matches, in_bank) ||
                    std::ranges::any_of(related, [&](const ClipInfo& clip) { return is_own_rig(clip) && in_bank(clip); });
                if (authored_clips) std::erase_if(matches, [&](const ClipInfo& clip) { return !in_bank(clip); });
                if (preferred.is_none() && !owned->second.shell_clips.empty()) {
                    std::vector<ClipInfo> shell_clips;
                    for (const auto& clip : clips)
                        if (std::ranges::binary_search(owned->second.shell_clips, clip.tag)) shell_clips.push_back(clip);
                    const auto before = matches.size();
                    add_shared_body_clips(pm, rigs, rig, *part.skeleton, shell_clips, related, matches, true);
                    authored_clips |= matches.size() != before;
                    for (auto& clip : matches)
                        clip.shell_specific = std::ranges::binary_search(owned->second.shell_clips, clip.tag);
                    std::stable_partition(matches.begin(), matches.end(), [](const ClipInfo& clip) { return clip.shell_specific; });
                }
            }
        }
        if (!authored_clips && (preferred.is_none() || matches.empty())) add_shared_body_clips(pm, rigs, rig, *part.skeleton, clips, related, matches);
        if (result && matches.empty() && !authored_clips) continue;
        result = PreviewAnimation{part.mesh->tag, *part.skeleton, std::move(rig), std::move(matches), {}, inferred, authored_clips};
        if (authored_clips || !result->clips.empty()) break;
    }
    if (result && preferred.is_none() && parts.size() > 1) {
        for (const auto& part : parts) {
            if (part.mesh->tag == result->model || !valid_skin(part)) continue;
            auto map = assembly_pose_map(result->skeleton, *part.skeleton);
            if (std::ranges::any_of(map, [](int32_t index) { return index > 0; })) {
                result->followers.push_back({part.mesh->tag, std::move(map)});
                continue;
            }
            // A co-authored part with its own rig can carry a separate track for the same event.
            // Require its own bank so that aliases such as "open" do not match unrelated meshes.
            if (!motions || part.rig.is_none()) continue;
            const auto owned = motions->find(part.mesh->tag.value);
            if (owned == motions->end()) continue;
            try {
                auto rig = load_animation_rig(pm, part.rig);
                auto compatible = compatible_animation_clips(pm, rigs, rig, related.empty() ? clips : related);
                std::erase_if(compatible, [&](const ClipInfo& clip) { return !std::ranges::binary_search(owned->second.clips, clip.tag); });
                PreviewAnimation::AnimatedPart synced{part.mesh->tag, *part.skeleton, std::move(rig), {}};
                for (const auto& source : result->clips) {
                    if (!source.name_hash || source.name_hash == 0x811C9DC5 || source.frames < 2) continue;
                    auto matches = [&](const ClipInfo& clip) {
                        return clip.tag != source.tag && clip.name_hash == source.name_hash && clip.frames == source.frames;
                    };
                    const auto first = std::ranges::find_if(compatible, matches);
                    if (first != compatible.end() && std::find_if(first + 1, compatible.end(), matches) == compatible.end())
                        synced.clips.emplace(source.tag, load_animation_clip(pm, first->tag));
                }
                if (!synced.clips.empty()) result->animated_parts.push_back(std::move(synced));
            } catch (const std::exception&) {}
        }
    }
    return result;
}

void prepare_preview_equipment(PackageManager& pm, PreparedMesh& mesh, PreviewAnimation& animation,
                               const ModelRigIndex& rigs, std::span<const ClipInfo> clips,
                               const std::unordered_map<uint32_t, DynamicModelMaterials>& materials) {
    // Authored humanoid rig node on the weapon side. The skeleton calls this node EF4BAB19.
    constexpr uint32_t weapon_socket = 0x88BBAC70;
    const auto& rig = animation.rig;
    for (uint16_t i = 0; i < rig.size(); ++i) {
        uint32_t hash = 0;
        std::memcpy(&hash, rig.node_layout.data() + size_t(i) * 72, sizeof(hash));
        if (hash != weapon_socket || !rig.object_space[i] || rig.skeleton_bone[i] >= animation.skeleton.size()) continue;
        const int32_t parent = animation.skeleton.parents[rig.skeleton_bone[i]];
        if (parent < 0) continue;
        const auto end = rig.skeleton_bone.end();
        const auto wrist = std::find(rig.skeleton_bone.begin(), end, uint16_t(parent));
        if (wrist == end || !rig.object_space[size_t(wrist - rig.skeleton_bone.begin())]) continue;
        animation.equipment_socket = i;
        animation.equipment_wrist = uint16_t(wrist - rig.skeleton_bone.begin());
        break;
    }
    if (!animation.equipment_socket) return;

    std::vector<std::pair<TagHash, const ClipInfo*>> matches;
    for (const auto& source : animation.clips) {
        if (!source.name_hash || source.name_hash == 0x811C9DC5 || source.frames <= 1) continue;
        const ClipInfo* paired = nullptr;
        for (const auto& candidate : clips) {
            if (!paired_equipment_clip(source, candidate)) continue;
            if (paired) { paired = nullptr; break; }
            paired = &candidate;
        }
        if (paired) matches.emplace_back(source.tag, paired);
    }
    if (matches.empty()) return;

    std::map<TagHash, AnimationRig> loaded_rigs;
    std::set<TagHash> tried, uploaded;
    PrepareCache equipment_cache;
    for (const auto& [source, paired] : matches) {
        try {
            auto source_clip = load_animation_clip(pm, source);
            const auto source_info = std::ranges::find(animation.clips, source, &ClipInfo::tag);
            if (source_info != animation.clips.end()) restrict_preview_clip(source_clip, *source_info);
            auto has_position = [&](uint16_t b) {
                return std::ranges::any_of(source_clip.translations, [b](const auto& t) { return t.bone == b && !t.frames.empty(); });
            };
            if (is_additive(rig, source_clip) || !has_position(*animation.equipment_socket) || !has_position(*animation.equipment_wrist)) continue;
        } catch (const std::exception& ex) {
            mesh.notes.push_back(std::format("animation equipment source {}: {}", source.str(), ex.what()));
            continue;
        }
        std::vector<TagHash> candidates;
        for (const auto& [tag, binding] : rigs) {
            if (binding.rig.is_none() || !materials.contains(tag)) continue;
            if (tried.insert(binding.rig).second) {
                try { loaded_rigs.emplace(binding.rig, load_animation_rig(pm, binding.rig)); }
                catch (const std::exception&) {}
            }
            const auto r = loaded_rigs.find(binding.rig);
            if (r != loaded_rigs.end() && r->second.size() == paired->bones && r->second.bone_groups == paired->bone_groups)
                candidates.emplace_back(tag);
        }
        std::ranges::sort(candidates);
        for (TagHash tag : candidates) {
            if (tag == mesh.tag || (!uploaded.contains(tag) &&
                std::ranges::find(mesh.attachments, tag, &PreparedMesh::tag) != mesh.attachments.end())) continue;
            try {
                const auto& binding = rigs.at(tag.value);
                auto skeleton = load_skeleton(pm, binding.skeleton);
                auto clip = load_animation_clip(pm, paired->tag);
                if (!uploaded.contains(tag)) {
                    auto part = prepare_dynamic_model(pm, tag, &materials.at(tag.value), -1, nullptr, &equipment_cache);
                    if (part.no_drawable || std::ranges::any_of(part.buffers, [&](const auto& b) {
                        return !b.skin.bones.empty() && b.skin.max_bone >= skeleton.size();
                    })) continue;
                    part.animation_equipment = true;
                    mesh.attachments.push_back(std::move(part));
                    uploaded.insert(tag);
                }
                animation.equipment.push_back({source, tag, std::move(skeleton), loaded_rigs.at(binding.rig), std::move(clip)});
            } catch (const std::exception& ex) {
                mesh.notes.push_back(std::format("animation equipment {}: {}", tag.str(), ex.what()));
            }
        }
    }
}

PreparedMesh prepare_mesh(PackageManager& pm, TagHash tag, const DynamicModelMaterials* materials,
                          const ChannelValues* channels) {
    const Entry* e = pm.entry(tag);
    if (e && e->reference == kClassDynamicModel) return prepare_dynamic_model(pm, tag, materials, -1, channels);
    return prepare_static_mesh(pm, tag, channels);
}

PreparedMesh prepare_static_mesh(PackageManager& pm, TagHash tag, const ChannelValues* channels, PrepareCache* cache) {
    ProfileScope profile_total("prepare.static.total");
    PreparedMesh out;
    if (cache) {
        std::lock_guard lk(*cache->mutex);
        if (!cache->ready) {
            PreparedMesh first;
            prepare_material_inputs(pm, first, nullptr);
            cache->global_channels = std::move(first.global_channels);
            cache->scopes = std::move(first.scopes);
            cache->ready = true;
        }
        if (channels) out.channel_overrides = *channels;
        out.global_channels = cache->global_channels;
        out.scopes = cache->scopes;
    } else {
        prepare_material_inputs(pm, out, channels);
    }
    out.tag = tag;
    ProfileScope profile_mesh("prepare.static.mesh_decode");
    StaticMesh mesh = load_static_mesh(pm, tag);
    profile_mesh.stop();
    TextureCache texture_cache;
    texture_cache.shared = cache;

    struct Pending { StaticMeshGroup group; StaticMeshPart part; Technique tech; };
    auto drawn = [](uint8_t st) { return st == 0 || st == kStageTransparent || st == kStageDistortion || st == kStageShadow; };
    std::vector<Pending> pending;
    std::array<uint8_t, 5> stage_lods{};
    for (const auto& g : mesh.groups)
        if (drawn(g.render_stage) && mesh.parts.at(g.part_index).index_count)
            stage_lods[stage_slot(g.render_stage)] |= std::max<uint8_t>(1, mesh.parts.at(g.part_index).lod_category);
    const bool all_lods = cache && cache->map_geometry;
    for (size_t g = 0; g < mesh.groups.size(); ++g) {
        const auto& gr = mesh.groups[g];
        if (!drawn(gr.render_stage) || g >= mesh.techniques.size() || mesh.techniques[g].is_none()) continue;
        const auto& part = mesh.parts.at(gr.part_index);
        const uint8_t stages = stage_lods[stage_slot(gr.render_stage)];
        const uint8_t highest = uint8_t(stages & -int(stages));
        if (!(std::max<uint8_t>(1, part.lod_category) & (all_lods ? stages : highest))) continue;
        try {
            Technique t = load_technique(pm, mesh.techniques[g]);
            if (t.stage(ShaderStage::Vertex).shader.is_none()) continue;
            if (t.stage(ShaderStage::Pixel).shader.is_none() && gr.render_stage != kStageShadow) continue;
            pending.push_back({gr, part, std::move(t)});
        } catch (const std::exception& ex) {
            if (gr.render_stage == 0) throw;
            out.notes.push_back(std::format("{} part {}: {}", tag.str(), gr.part_index, ex.what()));
        }
    }
    // Special parts outside the groups (SStaticMesh +0x20): their own buffers and LOD
    // categories, chosen like the groups' (the highest detail unless every LOD is kept).
    std::array<uint8_t, 5> special_lods{};
    for (const auto& sp : mesh.special_parts)
        if (sp.render_stage == kStageTransparent || sp.render_stage == kStageDistortion)
            special_lods[stage_slot(sp.render_stage)] |= std::max<uint8_t>(1, sp.lod_category);
    for (const auto& sp : mesh.special_parts) {
        if ((sp.render_stage != kStageTransparent && sp.render_stage != kStageDistortion) || sp.technique.is_none() || sp.index.is_none() || sp.vertex0.is_none()) continue;
        if (sp.primitive_type != 3 && sp.primitive_type != 5) continue;
        const auto available = special_lods[stage_slot(sp.render_stage)];
        if (!(std::max<uint8_t>(1, sp.lod_category) & (all_lods ? available : uint8_t(available & -int(available))))) continue;
        if (mesh.buffers.size() >= 255 || mesh.parts.size() >= 0xFFFF) break;
        try {
            Technique t = load_technique(pm, sp.technique);
            if (t.stage(ShaderStage::Vertex).shader.is_none() || t.stage(ShaderStage::Pixel).shader.is_none()) continue;
            // Parts sharing buffers share one set.
            uint8_t buffer = uint8_t(mesh.buffers.size());
            for (size_t b = 0; b < mesh.buffers.size(); ++b) {
                const auto& mb = mesh.buffers[b];
                if (mb.index == sp.index && mb.vertex0 == sp.vertex0 && mb.vertex1 == sp.vertex1 && mb.color == sp.color) buffer = uint8_t(b);
            }
            if (buffer == mesh.buffers.size()) mesh.buffers.push_back({sp.index, sp.vertex0, sp.vertex1, sp.color});
            const StaticMeshPart part{sp.index_start, sp.index_count, buffer, sp.lod_category, sp.primitive_type};
            const uint16_t index = uint16_t(mesh.parts.size());
            mesh.parts.push_back(part);
            pending.push_back({StaticMeshGroup{index, sp.render_stage, sp.input_layout}, part, std::move(t)});
        } catch (const std::exception& ex) {
            out.notes.push_back(std::format("{} special part (stage {}): {}", tag.str(), sp.render_stage, ex.what()));
        }
    }
    if (std::none_of(pending.begin(), pending.end(), [](const Pending& p) { return p.group.render_stage != kStageShadow; })) {
        if (!out.notes.empty()) throw std::runtime_error(out.notes.front());
        std::set<unsigned> stages;
        for (const auto& group : mesh.groups) stages.insert(group.render_stage);
        for (const auto& part : mesh.special_parts) stages.insert(part.render_stage);
        std::string names;
        for (auto stage : stages) names += std::format("{}{}", names.empty() ? "" : ", ", stage);
        throw std::runtime_error(std::format("{}: no colour pass with vertex and pixel shaders (stages: {})",
                                             tag.str(), names.empty() ? "none" : names));
    }
    out.lod = 0xFF;
    if (all_lods) out.lod_levels = 0;

    ProfileScope profile_buffers("prepare.static.buffers_bounds");
    V3 lo{1e30f, 1e30f, 1e30f}, hi{-1e30f, -1e30f, -1e30f};
    const V3 scale{mesh.mesh_scale, mesh.mesh_scale, mesh.mesh_scale};
    const V3 offset{mesh.mesh_offset[0], mesh.mesh_offset[1], mesh.mesh_offset[2]};
    std::map<uint8_t, uint32_t> buffer_sets;
    for (const auto& it : pending) {
        const auto [entry, inserted] = buffer_sets.try_emplace(it.part.buffer_index, uint32_t(out.buffers.size()));
        if (inserted) {
            const auto& bufs = mesh.buffers.at(it.part.buffer_index);
            auto& set = out.buffers.emplace_back();
            set.ib = load_index_buffer(pm, bufs.index);
            set.vb0 = load_vertex_buffer(pm, bufs.vertex0);
            if (!bufs.vertex1.is_none()) set.vb1 = load_vertex_buffer(pm, bufs.vertex1);
            if (!bufs.color.is_none()) set.color = load_vertex_buffer(pm, bufs.color).data;
        }
        const auto& set = out.buffers[entry->second];
        grow_bounds(set.ib, set.vb0, it.part, scale, offset, lo, hi);
    }
    out.center = (lo + hi) * 0.5f;
    out.radius = std::max(0.01f, std::sqrt(dot(hi - lo, hi - lo)) * 0.5f);

    // t2 instance data: one 80-byte record (3x4 rows, translation in w; +60 = mesh block offset),
    // then the mesh block: (offset.xyz, scale), (uv scale, uv offset).
    out.instance.assign(128, 0);
    const float rows[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    std::memcpy(out.instance.data(), rows, sizeof(rows));
    const uint32_t block = 80;
    std::memcpy(out.instance.data() + 60, &block, 4);
    const float mb[8] = {mesh.mesh_offset[0], mesh.mesh_offset[1], mesh.mesh_offset[2], mesh.mesh_scale,
                         mesh.texcoord_scale, mesh.texcoord_offset[0], mesh.texcoord_offset[1], 0};
    std::memcpy(out.instance.data() + 80, mb, sizeof(mb));
    // Mesh block +28 (u32): the VS reads the vertex colour stream as t0[min(vertex id, +28)].
    // The data tag leaves it 0 (the engine fills it), which gave every vertex the first colour.
    // The last colour index (estimate: the stream's element count - 1).
    size_t colours = 0;
    for (const auto& set : out.buffers) colours = std::max(colours, set.color.size() / 4);
    if (colours) {
        const uint32_t last = uint32_t(colours - 1);
        std::memcpy(out.instance.data() + 80 + 28, &last, 4);
    }

    profile_buffers.stop();
    ProfileScope profile_groups("prepare.static.build_groups");
    for (auto& p : pending) {
        try {
            out.groups.push_back(cached_group(pm, p.tech, p.part, p.group.part_index, p.group.input_layout, texture_cache, out.scopes,
                                              p.group.render_stage == kStageTransparent));
            out.groups.back().stage = p.group.render_stage;
            out.groups.back().buffers = buffer_sets.at(p.part.buffer_index);
            out.groups.back().lod_mask = all_lods ? std::max<uint8_t>(1, p.part.lod_category) : 1;
            if (all_lods) out.lod_levels |= out.groups.back().lod_mask;
            if (p.group.render_stage != kStageShadow) {
                const uint8_t detail = uint8_t(std::countr_zero(std::max<uint8_t>(1, p.part.lod_category)));
                out.lod = std::min(out.lod, detail);
            }
        } catch (const std::exception& ex) {
            if (p.group.render_stage == 0) throw;
            out.notes.push_back(std::format("{} part {}: {}", tag.str(), p.group.part_index, ex.what()));
        }
    }
    if (out.groups.empty()) throw std::runtime_error(out.notes.front());
    if (out.lod == 0xFF) out.lod = 0;
    return out;
}

PreparedMesh prepare_terrain(PackageManager& pm, const Terrain& terrain, const std::vector<std::vector<InputElement>>& layouts,
                             PrepareCache* cache) {
    ProfileScope profile_total("prepare.terrain.total");
    PreparedMesh out;
    if (cache) {
        std::lock_guard lk(*cache->mutex);
        if (!cache->ready) {
            PreparedMesh first;
            prepare_material_inputs(pm, first, nullptr);
            cache->global_channels = std::move(first.global_channels);
            cache->scopes = std::move(first.scopes);
            cache->ready = true;
        }
        out.global_channels = cache->global_channels;
        out.scopes = cache->scopes;
    } else {
        prepare_material_inputs(pm, out, nullptr);
    }
    out.tag = terrain.tag;
    out.buffers.emplace_back();
    auto& set = out.buffers.back();
    set.ib = load_index_buffer(pm, terrain.index);
    set.vb0 = load_vertex_buffer(pm, terrain.vertex0);
    set.vb1 = load_vertex_buffer(pm, terrain.vertex1);
    // The game layout whose streams have exactly these strides (int16x4 position; normal + uv).
    int layout = -1;
    for (size_t l = 0; l < layouts.size() && layout < 0; ++l) {
        uint32_t stride[4]{};
        bool position = false;
        for (const auto& e : layouts[l]) {
            if (e.buffer < 4) stride[e.buffer] += e.size;
            position |= _stricmp(e.semantic, "POSITION") == 0 && e.buffer == 0;
            if (e.instanced) stride[3] += 1000;
        }
        if (position && stride[0] == set.vb0.stride && stride[1] == set.vb1.stride && !stride[2] && !stride[3] &&
            layouts[l].size() == 3)
            layout = int(l);
    }
    if (layout < 0) throw std::runtime_error(std::format("terrain {}: no game input layout for strides {}/{}", terrain.tag.str(),
                                                         set.vb0.stride, set.vb1.stride));
    TextureCache texture_cache;
    texture_cache.shared = cache;
    for (size_t i = 0; i < terrain.parts.size(); ++i) {
        const auto& tp = terrain.parts[i];
        if (tp.detail != 0 || tp.group >= terrain.groups.size() || tp.technique.is_none()) continue;
        Technique t = load_technique(pm, tp.technique);
        if (t.stage(ShaderStage::Vertex).shader.is_none() || t.stage(ShaderStage::Pixel).shader.is_none()) continue;
        StaticMeshPart part{tp.index_start, tp.index_count, 0, 1, 5};  // strips
        out.groups.push_back(build_group(pm, t, part, uint16_t(i), uint8_t(layout), texture_cache, out.scopes));
        auto& g = out.groups.back();
        const auto& group = terrain.groups[tp.group];
        // PS t14: the group's dyemap (goriath binds it there; the PS declares t14).
        if (!group.dyemap.is_none()) {
            g.textures[14] = cached_texture(pm, group.dyemap, texture_cache);
            g.ps_sources.textures[14] = group.dyemap;
        }
        g.own_cbuffers[{ShaderStage::Vertex, 11}] = {
            float4{terrain.offset[0], terrain.offset[1], terrain.offset[2], terrain.offset[3]},
            float4{group.texcoord[0], group.texcoord[1], group.texcoord[2], group.texcoord[3]}, float4{}, float4{}};
    }
    if (out.groups.empty()) throw std::runtime_error(std::format("terrain {}: no high-detail parts with shaders", terrain.tag.str()));
    // The VS: world = ((pos.xy + offset.xy) / 64, (pos.z + offset.z + (pos.w + offset.w) * 65536) / 8192).
    out.center = {(terrain.lo[0] + terrain.hi[0]) * 0.5f, (terrain.lo[1] + terrain.hi[1]) * 0.5f, (terrain.lo[2] + terrain.hi[2]) * 0.5f};
    const V3 ext{terrain.hi[0] - terrain.lo[0], terrain.hi[1] - terrain.lo[1], terrain.hi[2] - terrain.lo[2]};
    out.radius = std::max(0.01f, std::sqrt(dot(ext, ext)) * 0.5f);
    out.instance.assign(128, 0);
    const float rows[12] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    std::memcpy(out.instance.data(), rows, sizeof(rows));
    const uint32_t block = 80;
    std::memcpy(out.instance.data() + 60, &block, 4);
    return out;
}

PreparedMesh prepare_map_decal_volumes(PackageManager& pm, const MapDecalVolumes& volumes,
                                      PrepareCache* cache) {
    PreparedMesh out;
    out.tag = volumes.tag;
    out.projected_decals = true;
    if (cache) {
        std::lock_guard lock(*cache->mutex);
        if (!cache->ready) {
            prepare_material_inputs(pm, out, nullptr);
            cache->global_channels = out.global_channels;
            cache->scopes = out.scopes;
            cache->ready = true;
        }
        out.global_channels = cache->global_channels;
        out.scopes = cache->scopes;
    } else {
        prepare_material_inputs(pm, out, nullptr);
    }
    auto& streams = out.buffers.emplace_back();
    streams.vb0 = load_vertex_buffer(pm, volumes.vertices);
    streams.vb1 = load_vertex_buffer(pm, volumes.instances);
    if (!streams.vb0.stride || streams.vb0.data.size() / streams.vb0.stride < kDecalBoxVertices || !streams.vb1.stride)
        throw std::runtime_error("Invalid projected decal streams: " + volumes.tag.str());
    TextureCache textures;
    textures.shared = cache;
    for (const auto& set : volumes.sets) {
        if (size_t(set.first) + set.count > streams.vb1.data.size() / streams.vb1.stride)
            throw std::runtime_error("Projected decal set exceeds the instance stream: " + volumes.tag.str());
        try {
            const auto technique = load_technique(pm, set.technique);
            auto group = build_group(pm, technique, {0, kDecalBoxVertices, 0, 1, 3}, set.first, 17, textures, out.scopes);
            group.stage = kStageProjectedDecal;
            group.decal_volume = set;
            out.groups.push_back(std::move(group));
        } catch (const std::exception& ex) {
            out.notes.push_back(std::format("{} projected decal {}: {}", volumes.tag.str(), set.technique.str(), ex.what()));
        }
    }
    return out;
}

PreparedMesh prepare_map_decal(PackageManager& pm, const MapDecal& decal,
                               const std::vector<std::vector<InputElement>>& layouts, PrepareCache* cache) {
    PreparedMesh out;
    if (cache) {
        std::lock_guard lk(*cache->mutex);
        if (!cache->ready) {
            prepare_material_inputs(pm, out, nullptr);
            cache->global_channels = out.global_channels;
            cache->scopes = out.scopes;
            cache->ready = true;
        }
        out.global_channels = cache->global_channels;
        out.scopes = cache->scopes;
    } else {
        prepare_material_inputs(pm, out, nullptr);
    }
    out.tag = decal.collection;
    out.dynamic = true;  // authored rigid_model transform and position decode
    auto& buffers = out.buffers.emplace_back();
    buffers.ib = load_index_buffer(pm, decal.index);
    buffers.vb0 = load_vertex_buffer(pm, decal.vertex);
    const uint32_t index_stride = buffers.ib.is_32bit ? 4 : 2;
    if (!decal.triangle_count || buffers.ib.data.size() != uint64_t(decal.triangle_count) * 3 * index_stride ||
        buffers.vb0.stride != 32 || buffers.vb0.data.empty() || buffers.vb0.data.size() % 32)
        throw std::runtime_error("Invalid map decal geometry: " + decal.vertex.str());

    constexpr std::array semantics{"POSITION", "TEXCOORD", "NORMAL", "TANGENT", "COLOR"};
    constexpr std::array formats{13u, 37u, 13u, 13u, 28u};
    const auto layout = std::ranges::find_if(layouts, [&](const auto& elements) {
        if (elements.size() != semantics.size()) return false;
        for (size_t i = 0; i < semantics.size(); ++i) {
            const auto& e = elements[i];
            if (e.buffer || e.instanced || e.semantic_index || e.dxgi_format != formats[i] ||
                std::string_view(e.semantic) != semantics[i]) return false;
        }
        return true;
    });
    if (layout == layouts.end()) throw std::runtime_error("Missing original map decal vertex layout");
    const auto technique = load_technique(pm, decal.technique);
    TextureCache textures;
    textures.shared = cache;
    out.groups.push_back(build_group(pm, technique, {0, decal.triangle_count * 3, 0, 1, 3},
                                     uint16_t(decal.ordinal), uint8_t(layout - layouts.begin()), textures, out.scopes));
    out.groups.back().stage = kStageDecal;
    out.model_cb[4] = decal.scale;
    out.model_cb[5] = decal.offset;
    out.model_cb[6] = decal.uv;
    out.center = {decal.offset[0], decal.offset[1], decal.offset[2]};
    out.radius = std::hypot(decal.scale[0], decal.scale[1], decal.scale[2]);
    return out;
}

void StaticMeshScene::upload(Gpu& gpu, PreparedMesh&& mesh, const std::vector<std::vector<InputElement>>& layouts) {
    release(gpu);
    dynamic_ = mesh.dynamic;
    const std::array<float, 12> identity{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    const TagHash tag = mesh.tag;
    auto parts = std::move(mesh.attachments);
    assembled_ = !parts.empty();
    standalone_decal_ = mesh.dynamic && !assembled_ && std::ranges::all_of(mesh.groups, [](const auto& group) {
        return group.stage == kStageDecal;
    });
    // Each part's skin stream and object constants share its own packing origin.
    std::vector<std::pair<V3, float>> bounds{{mesh.center, mesh.radius}};
    V3 lo = mesh.center - V3{mesh.radius, mesh.radius, mesh.radius};
    V3 hi = mesh.center + V3{mesh.radius, mesh.radius, mesh.radius};
    add_mesh(gpu, std::move(mesh), layouts, std::span(&identity, 1));
    for (auto& part : parts) {
        if (part.animation_equipment) {
            pending_equipment_.push_back(std::move(part));
            continue;
        }
        const TagHash part_tag = part.tag;
        const V3 r{part.radius, part.radius, part.radius};
        const V3 a = part.center - r, b = part.center + r;
        try {
            const float radius = part.radius;
            const V3 center = part.center;
            add_mesh(gpu, std::move(part), layouts, std::span(&identity, 1));
            bounds.emplace_back(center, radius);
            lo = {std::min(lo.x, a.x), std::min(lo.y, a.y), std::min(lo.z, a.z)};
            hi = {std::max(hi.x, b.x), std::max(hi.y, b.y), std::max(hi.z, b.z)};
        } catch (const std::exception& ex) {
            notes_.push_back(std::format("{}: {}", part_tag.str(), ex.what()));
        }
    }
    const V3 center = (hi + lo) * 0.5f;
    float radius = 0;
    for (const auto& [part_center, part_radius] : bounds) {
        const V3 offset = part_center - center;
        radius = std::max(radius, std::sqrt(dot(offset, offset)) + part_radius);
    }
    finish(gpu, tag, center, radius);
}

void StaticMeshScene::begin_map(Gpu& gpu) {
    release(gpu);
    map_geometry_ = true;
}

void StaticMeshScene::finish(Gpu& gpu, TagHash tag, V3 center, float radius) {
    resolve_pipelines();
    gpu.flush();  // texture uploads
    tag_ = tag;
    center_ = center;
    radius_ = radius;
}

void StaticMeshScene::add_mesh(Gpu& gpu, PreparedMesh&& mesh, const std::vector<std::vector<InputElement>>& layouts,
                               std::span<const std::array<float, 12>> placements, std::span<const float> sky_order) {
    // These authored models are hidden in the map by user request, including activity placements.
    // 80B06EA9 is the red striped 75 m field volume placed by entity 80B0C913 on Dire Marsh.
    if (map_geometry_ && mesh.dynamic && is_hidden_map_model(mesh.tag, mesh.direct_tfx)) return;
    if (!sky_order.empty() && (!mesh.dynamic || sky_order.size() != placements.size()))
        throw std::invalid_argument("Sky order requires one key per dynamic placement");
    scopes_resolved_ = false;
    // All or nothing: a mesh that fails validation leaves no partial parts behind.
    const size_t items = items_.size(), sets = sets_.size(), infos = info_.size(), transparent = transparent_count(), distortion = distortion_items_.size();
    const size_t instances = instance_total_, culls = cull_groups_.size(), curtains = curtains_.size();
    const size_t uncullable = uncullable_opaque_.size();
    const size_t decals = decal_items_.size(), projected_decals = projected_decal_items_.size();
    try {
        if (mesh.curtain_skeleton && map_geometry_ && adding_actor_ < 0 && sky_order.empty()) {
            for (const auto& rows : placements) {
                PreparedMesh piece = mesh;
                const size_t first_set = sets_.size();
                add_mesh_parts(gpu, std::move(piece), layouts, std::span(&rows, 1), {});
                const auto index = int32_t(curtains_.size());
                curtains_.push_back({mesh.curtain_skeleton, rows, std::vector<float>(mesh.bone_count),
                                     {mesh.tag, {}, {}}});
                for (size_t s = first_set; s < sets_.size(); ++s) sets_[s].curtain = index;
                retire_prepared(std::move(piece));
            }
        } else {
            add_mesh_parts(gpu, std::move(mesh), layouts, placements, sky_order);
        }
        retire_prepared(std::move(mesh));
        ++shadow_generation_;
        ++static_shadow_generation_;
    } catch (...) {
        try { gpu.flush(); } catch (...) {}
        for (size_t k = items; k < items_.size(); ++k) {
            if (!items_[k].owns_srv) continue;
            gpu.srv().free(items_[k].srv_first, kItemSrvs * items_[k].srv_copies);
            std::erase_if(table_cache_, [&](const auto& e) { return e.second == items_[k].srv_first; });
        }
        std::erase_if(pending_pipelines_, [&](const PendingPipeline& p) { return p.item >= items; });
        items_.resize(items);
        transparent_items_.resize(transparent);
        distortion_items_.resize(distortion);
        decal_items_.resize(decals);
        projected_decal_items_.resize(projected_decals);
        for (size_t k = sets; k < sets_.size(); ++k)
            if (sets_[k].heap_model_srv != UINT32_MAX) gpu.srv().free(sets_[k].heap_model_srv, 1);
        sets_.resize(sets);
        info_.resize(infos);
        instance_total_ = instances;
        cull_groups_.resize(culls);
        curtains_.resize(curtains);
        uncullable_opaque_.resize(uncullable);
        throw;
    }
}

void StaticMeshScene::resolve_pipelines() {
    if (pending_pipelines_.empty()) return;
    ProfileScope profile_resolve("add.pso.resolve");
    for (auto& p : pending_pipelines_) {
        const PipelineResult& r = p.future.get();
        auto& it = items_[p.item];
        if (p.shadow) {
            it.shadow_pso = r.pso;  // none: the part casts no sun shadow
        } else {
            it.pso = r.pso;
            if (!r.pso) notes_.push_back(std::format("{} part {}: not drawn: {}", it.technique.str(), it.part.index_start, r.error));
        }
    }
    pending_pipelines_.clear();
}

GpuBuffer StaticMeshScene::upload_constants(Gpu& gpu, const std::vector<float4>& values) {
    const size_t bytes = values.size() * sizeof(float4);
    uint64_t h = 1469598103934665603ull ^ bytes;
    const auto* p = reinterpret_cast<const uint64_t*>(values.data());  // float4: whole 8-byte words
    for (size_t i = 0; i < bytes / 8; ++i) h = (h ^ p[i]) * 1099511628211ull ^ (h >> 29);
    auto& bucket = constant_cache_[h];
    for (const auto& [content, buffer] : bucket)
        if (content.size() == values.size() && std::memcmp(content.data(), values.data(), bytes) == 0) return buffer;
    auto buffer = arena_.upload(gpu, values.data(), bytes);
    bucket.emplace_back(values, buffer);
    return buffer;
}

std::shared_ptr<const StaticMeshScene::ShaderReflection> StaticMeshScene::reflect(TagHash tag, std::span<const uint8_t> code) {
    auto parse = [&] {
        auto r = std::make_shared<ShaderReflection>();
        if (code.empty()) return std::shared_ptr<const ShaderReflection>(std::move(r));
        r->bindings = shader_bindings(code);
        for (const auto& b : r->bindings)
            if (b.type == BindingType::Srv && b.space == 0)
                for (uint32_t reg = b.lower; reg <= b.upper && reg < 32; ++reg) r->kinds[reg] = b.kind;
        r->inputs = shader_inputs(code);
        r->outputs = shader_outputs(code);
        return std::shared_ptr<const ShaderReflection>(std::move(r));
    };
    if (tag.is_none()) return parse();
    const uint64_t key = uint64_t(tag.value) << 32 | uint32_t(code.size());
    auto& slot = reflection_cache_[key];
    if (!slot) slot = parse();
    return slot;
}

// The vertex ranges the prepared parts of one buffer set index (dynamic models keep every LOD's
// vertices in one stream, but only the chosen parts are drawn, so only those need posing).
static std::vector<std::pair<uint32_t, uint32_t>> used_vertex_ranges(const PreparedMesh& mesh, size_t buffer, size_t vertices) {
    std::vector<uint8_t> used(vertices, 0);
    const auto& ib = mesh.buffers[buffer].ib;
    const size_t width = ib.is_32bit ? 4 : 2, count = ib.data.size() / width;
    for (const auto& g : mesh.groups) {
        if (g.buffers != buffer) continue;
        const size_t end = std::min<size_t>(size_t(g.part.index_start) + g.part.index_count, count);
        for (size_t i = g.part.index_start; i < end; ++i) {
            uint32_t v = 0;
            std::memcpy(&v, ib.data.data() + i * width, width);
            if (v < vertices) used[v] = 1;
        }
    }
    std::vector<std::pair<uint32_t, uint32_t>> ranges;
    for (size_t v = 0; v < vertices;) {
        if (!used[v]) { ++v; continue; }
        size_t e = v;
        while (e < vertices && used[e]) ++e;
        // Bridge short gaps: fewer, longer ranges skin faster than skipping a few vertices.
        if (!ranges.empty() && v - ranges.back().second <= 64) ranges.back().second = uint32_t(e);
        else ranges.push_back({uint32_t(v), uint32_t(e)});
        v = e;
    }
    return ranges;
}

void StaticMeshScene::add_mesh_parts(Gpu& gpu, PreparedMesh&& mesh, const std::vector<std::vector<InputElement>>& layouts,
                                     std::span<const std::array<float, 12>> placements, std::span<const float> sky_order) {
    ProfileScope profile_total("add.mesh_parts.total");
    ID3D12Device* dev = gpu.device();
    const bool first_mesh = sets_.empty();
    if (dynamic_ && (!mesh.dynamic || placements.size() != 1))
        throw std::runtime_error("each model in an entity preview needs one placement");
    if (placements.empty()) throw std::runtime_error("mesh has no placements");
    const uint32_t set_base = uint32_t(sets_.size());
    std::shared_ptr<const ChannelValues> model_channels;
    if (mesh.dynamic) model_channels = std::make_shared<ChannelValues>(mesh.channel_defaults);
    if (first_mesh) {
        center_ = mesh.center;
        radius_ = mesh.radius;
        lod_ = mesh.lod;
        dynamic_parts_ = mesh.dynamic && !dynamic_;
        model_cb_ = mesh.model_cb;
        notes_ = mesh.notes;
        channels_ = mesh.channels;
        channel_overrides_ = mesh.channel_overrides;
        channel_defaults_ = std::move(mesh.channel_defaults);
        material_externs_ = std::make_unique<ExternStore>();
        if (mesh.global_channels) material_externs_->channels = *mesh.global_channels;
        global_base_ = material_externs_->channels;
    } else {
        dynamic_parts_ |= mesh.dynamic && !dynamic_;
        for (const auto& n : mesh.notes) notes_.push_back(n);
        for (auto& [h, v] : mesh.channel_defaults) channel_defaults_.emplace(h, v);
        for (auto& [h, u] : mesh.channels) channels_.emplace(h, u);
    }

    if (!map_geometry_ && mesh.region_hidden_parts)
        material_externs_->note_estimate("preview: one permutation per region, intact state",
                                         "prefer standard/default, then the most widely shared authored option without spawn tags");
    if (mesh.decorator_decode) {
        auto& ext = *material_externs_;
        for (uint32_t i = 0; i < 6; ++i) ext.set(73, 0x20 + i * 16, (*mesh.decorator_decode)[i]);
        // VS 80AD3DDD uses cb0[81] as translation and cb0[82] as a
        // quaternion. A zero quaternion collapses every vertex to one point.
        ext.estimate(73, 0, float4{0, 0, 0, 1}, "standalone decorator: identity parent translation");
        ext.estimate(73, 16, float4{0, 0, 0, 1}, "standalone decorator: identity parent rotation");
        ext.zero_when_missing(73, "decorator preview: single placement stream, no indirect buffer indexing");
        ext.zero_when_missing(48, "decorator preview: no level wind parameters");
        ext.note_estimate("decorator preview: up to 64 records from one cluster", "standalone sample of the original layout 26 stream");
    }
    if (mesh.inferred_material_row)
        material_externs_->note_estimate("preview: alternate material row",
                                         "default has null techniques, choose a single row covering the most required variants");
    if (mesh.inferred_dynamic_lod)
        material_externs_->note_estimate("dynamic model alternates: only the lowest external identifier is drawn",
                                         "same material with matching geometry (preview) or approximate bounds and counts (map)");
    if (mesh.tag == AssetTag{0x80A4A511, 0x80A621F2}.in(mesh.direct_tfx) && mesh.region_hidden_parts)
        material_externs_->note_estimate("UESC turret mount: authored default permutation",
                                         "per-placement mount tags are unresolved");
    if (mesh.curtain_skeleton && map_geometry_)
        material_externs_->note_estimate("strip curtains: camera contact and hinge relaxation",
                                         "uses authored strip bones with an estimated contact radius and damping");

    if (std::ranges::any_of(mesh.buffers, [](const auto& b) { return b.float_positions && !b.skin.bones.empty(); }))
        material_externs_->note_estimate("cloth mesh: posed by its skin weights only",
                                         "the game's cloth simulation (sway, collision) is not decoded");

    if (mesh.distance_field_preview)
        material_externs_->note_estimate("distance-field preview: bounds from the initial spheres; default dissolve 0 if unset",
                                         "native vertex material evaluated at time zero; activation and later bounds depend on runtime channels");
    if (mesh.inferred_transparent_stage)
        material_externs_->note_estimate("HDR colour and motion material drawn in the transparent pass",
                                         "the shader writes colour at target 0 and motion at target 4");
    // Instance index stream (0..n-1) and t2: n 80-byte records (3x4 rows, translation in w;
    // +60 = byte offset of the mesh block), then the mesh block from the prepared single record.
    const uint32_t n = uint32_t(placements.size());
    std::vector<uint32_t> iota(n);
    for (uint32_t i = 0; i < n; ++i) iota[i] = i;
    ProfileScope profile_geometry("add.geometry_upload");
    const GpuBuffer inst = arena_.upload(gpu, iota.data(), iota.size() * 4);
    GpuBuffer t2;
    if (!mesh.dynamic && !mesh.projected_decals) {
        if (mesh.instance.size() < 112) throw std::runtime_error("Missing original mesh instance data");
        std::vector<uint8_t> data(size_t(n) * 80 + 48, 0);
        const uint32_t block = n * 80;
        for (uint32_t i = 0; i < n; ++i) {
            std::memcpy(data.data() + size_t(i) * 80, placements[i].data(), 48);
            std::memcpy(data.data() + size_t(i) * 80 + 60, &block, 4);
        }
        std::memcpy(data.data() + block, mesh.instance.data() + 80, 32);
        t2 = arena_.upload(gpu, data.data(), data.size());
    }
    uint32_t cull = UINT32_MAX;
    // Texture-space bakes draw every placement, whatever the camera sees (map export, 3.143).
    const bool bake = std::any_of(mesh.groups.begin(), mesh.groups.end(), [](const auto& g) { return !g.bake_gs.empty(); });
    if (map_geometry_ && !bake && !mesh.projected_decals && (!mesh.dynamic || (sky_order.empty() && adding_actor_ < 0))) {
        CullGroup group;
        group.dynamic = mesh.dynamic;
        group.patrol_start = mesh.patrol_start;
        group.first_item = items_.size();
        group.first_set = set_base;
        group.set_count = uint32_t(mesh.buffers.size());
        group.spheres.reserve(n);
        for (const auto& m : placements) {
            const V3 c = mesh.center;
            const V3 x{m[0], m[4], m[8]}, y{m[1], m[5], m[9]}, z{m[2], m[6], m[10]};
            // Maximum row sum of A^T A bounds the squared length for nonuniform scale or shear.
            const float xy = std::fabs(dot(x,y)), xz = std::fabs(dot(x,z)), yz = std::fabs(dot(y,z));
            const float scale = std::sqrt(std::max({dot(x,x) + xy + xz, dot(y,y) + xy + yz, dot(z,z) + xz + yz}));
            const V3 center = x * c.x + y * c.y + z * c.z + V3{m[3], m[7], m[11]};
            const float r = (mesh.radius + (mesh.curtain_skeleton ? 0.8f : 0.0f)) * scale;
            group.spheres.push_back({center.x, center.y, center.z, r});
        }
        const auto bounds = [](std::span<const float4> spheres) {
            if (spheres.size() == 1) return spheres.front();
            V3 lo{INFINITY, INFINITY, INFINITY}, hi{-INFINITY, -INFINITY, -INFINITY};
            for (const auto& [x, y, z, r] : spheres) {
                lo = {std::min(lo.x, x - r), std::min(lo.y, y - r), std::min(lo.z, z - r)};
                hi = {std::max(hi.x, x + r), std::max(hi.y, y + r), std::max(hi.z, z + r)};
            }
            const auto center = (hi + lo) * 0.5f, extent = (hi - lo) * 0.5f;
            return float4{center.x, center.y, center.z, std::sqrt(dot(extent, extent))};
        };
        const std::span<const float4> spheres(group.spheres);
        group.bounds = bounds(spheres);
        if (spheres.size() >= 2 * CullGroup::kChunkSize)
            for (size_t first = 0; first < spheres.size(); first += CullGroup::kChunkSize)
                group.chunk_bounds.push_back(bounds(spheres.subspan(first, std::min<size_t>(CullGroup::kChunkSize, spheres.size() - first))));
        group.levels = mesh.lod_levels ? mesh.lod_levels : 1;
        if (std::popcount(group.levels) > 1 && material_externs_)
            material_externs_->note_estimate("static mesh LOD: highest available detail within 25 m of the bounds; farther LOD uses a 1080p reference projection",
                                             "engine LOD distances not decoded");
        cull = uint32_t(cull_groups_.size());
        cull_groups_.push_back(std::move(group));
    }
    // All vertex streams of this model use the same immutable object cbuffer per placement.
    GpuBuffer placement_constants;
    if (mesh.dynamic) {
        std::vector<PlacementConstants> constants(n);
        for (uint32_t i = 0; i < n; ++i) {
            const auto& p = placements[i];
            auto& cb = constants[i].values;
            std::copy(mesh.model_cb.begin(), mesh.model_cb.end(), cb.begin());
            cb[0] = {p[0], p[4], p[8], 0};
            cb[1] = {p[1], p[5], p[9], 0};
            cb[2] = {p[2], p[6], p[10], 0};
            cb[3] = {p[3], p[7], p[11], 1};
            for (size_t c = 0; c < 4; ++c) cb[8 + c] = cb[c];  // previous world transform
        }
        placement_constants = arena_.upload(gpu, constants.data(), constants.size() * sizeof(PlacementConstants));
    }
    instance_total_ += n;
    auto upload_geometry = [&](const auto& buffer) {
        if (buffer.data_tag.is_none()) return arena_.upload(gpu, buffer.data.data(), buffer.data.size());
        if (const auto it = geometry_cache_.find(buffer.data_tag.value); it != geometry_cache_.end())
            return it->second;
        auto uploaded = arena_.upload(gpu, buffer.data.data(), buffer.data.size());
        return geometry_cache_.emplace(buffer.data_tag.value, std::move(uploaded)).first->second;
    };
    for (const auto& b : mesh.buffers) {
        BufferSet set;
        if (!mesh.projected_decals) set.ib = upload_geometry(b.ib);
        set.vb0 = upload_geometry(b.vb0);
        if (!b.vb1.data.empty()) set.vb1 = upload_geometry(b.vb1);
        set.ibv = {set.ib.gpu, UINT(b.ib.data.size()), b.ib.is_32bit ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT};
        set.vbv[0] = {set.vb0.gpu, UINT(b.vb0.data.size()), b.vb0.stride};
        if (set.vb1) set.vbv[1] = {set.vb1.gpu, UINT(b.vb1.data.size()), b.vb1.stride};
        set.inst = inst;
        set.t2 = t2;
        set.instances = n;
        set.cull = cull;
        set.vbv[2] = {inst.gpu, n * 4, 4};
        set.dynamic = mesh.dynamic;
        // Standalone statics have no map CullGroup. Transparent sorting still needs
        // the original instance transforms and the model-space centre.
        if (mesh.dynamic || cull == UINT32_MAX) {
            set.model_center = mesh.center;
            set.placements.assign(placements.begin(), placements.end());
        }
        if (mesh.dynamic) {
            set.model = mesh.tag;
            set.object_cb = placement_constants;
            set.sky_order.assign(sky_order.begin(), sky_order.end());
            set.model_channels = model_channels;
            set.exfil_device = mesh.exfil_device;
            if (mesh.animation_equipment) set.equipment = std::make_unique<BufferSet::EquipmentPlacement>(BufferSet::EquipmentPlacement{mesh.model_cb});
            if (assembled_) {
                std::copy_n(mesh.model_cb.begin(), set.model_parameters.size(), set.model_parameters.begin());
            }
        }
        if (mesh.dynamic) {
            auto up = [&](const std::vector<uint32_t>& v) -> ComPtr<ID3D12Resource> {
                return v.empty() ? ComPtr<ID3D12Resource>{} : gpu.upload(v.data(), v.size() * 4);
            };
            const bool cpu_skin = dynamic_ || adding_actor_ >= 0 || mesh.curtain_skeleton;
            if (cpu_skin && !b.skin.bones.empty() && b.skin_pos.size() == b.skin.bones.size() * 2 && b.vb0.stride == 24) {
                // Posed on the CPU (update_skin); the first render uploads the bind pose.
                const size_t bytes = b.skin_pos.size() * 4;
                const bool gpu_skin = ensure_skin_pipeline(gpu);
                const auto uav = gpu_skin ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS : D3D12_RESOURCE_FLAG_NONE;
                set.skin_pos = gpu.buffer(bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST, uav);
                set.skin_normal = gpu.buffer(bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST, uav);
                set.vb0_cpu = b.vb0.data;
                set.skin = b.skin;
                set.skin_scale = {mesh.model_cb[4][0], mesh.model_cb[4][1], mesh.model_cb[4][2]};
                set.skin_offset = {mesh.model_cb[5][0], mesh.model_cb[5][1], mesh.model_cb[5][2]};
                if (gpu_skin) {
                    // Bind pose decoded as update_skin's CPU path reads it: position, normal,
                    // tangent, 4 bones (u16 pairs), 4 weights.
                    const size_t n = b.skin.bones.size();
                    std::vector<uint32_t> src(n * 15);
                    for (size_t i = 0; i < n; ++i) {
                        const uint8_t* v = b.vb0.data.data() + i * 24;
                        const float f[9] = {s16(v) * set.skin_scale.x + set.skin_offset.x, s16(v + 2) * set.skin_scale.y + set.skin_offset.y,
                                            s16(v + 4) * set.skin_scale.z + set.skin_offset.z, s16(v + 8), s16(v + 10), s16(v + 12),
                                            s16(v + 16), s16(v + 18), s16(v + 20)};
                        uint32_t* d = src.data() + i * 15;
                        std::memcpy(d, f, sizeof(f));
                        const auto& bk = b.skin.bones[i];
                        d[9] = bk[0] | (uint32_t(bk[1]) << 16);
                        d[10] = bk[2] | (uint32_t(bk[3]) << 16);
                        std::memcpy(d + 11, b.skin.weights[i].data(), 16);
                    }
                    set.skin_src = gpu.buffer(src.size() * 4, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST);
                    gpu.stage_copy(set.skin_src.Get(), 0, src.data(), src.size() * 4);
                } else {
                    for (auto& u : set.skin_upload) u = gpu.buffer(bytes * 2, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
                }
                set.skin_pack_offset = {mesh.model_cb[13][0], mesh.model_cb[13][1], mesh.model_cb[13][2]};
                set.skin_range = mesh.model_cb[13][3];
                if (!map_geometry_ && n == 1 && !set.equipment) {
                    set.preview_skin_cb = std::make_unique<PlacementConstants>();
                    auto& cb = set.preview_skin_cb->values;
                    std::ranges::copy(mesh.model_cb, cb.begin());
                    for (size_t col = 0; col < 4; ++col)
                        cb[col] = cb[8 + col] = {placements[0][col], placements[0][4+col], placements[0][8+col], col == 3 ? 1.f : 0.f};
                }
                set.skin_ranges = used_vertex_ranges(mesh, size_t(&b - mesh.buffers.data()), b.skin.bones.size());
                skinned_ = skin_dirty_ = true;
            } else if (cpu_skin && b.float_positions && !b.skin.bones.empty() &&
                       b.skin.bones.size() * 48 <= b.vb0.data.size()) {
                // Float vertices (cloth): posed on the CPU into vb0 itself; the first render uploads
                // the bind pose.
                const size_t bytes = b.skin.bones.size() * 48;
                set.vb0 = {gpu.buffer(bytes, D3D12_HEAP_TYPE_DEFAULT, D3D12_RESOURCE_STATE_COPY_DEST), 0, bytes, 0};
                set.vb0.gpu = set.vb0.resource->GetGPUVirtualAddress();
                set.vbv[0] = {set.vb0.gpu, UINT(bytes), 48};
                for (auto& u : set.skin_upload) u = gpu.buffer(bytes, D3D12_HEAP_TYPE_UPLOAD, D3D12_RESOURCE_STATE_GENERIC_READ);
                set.vb0_cpu = b.vb0.data;
                set.skin = b.skin;
                set.float_vertices = true;
                set.skin_ranges = used_vertex_ranges(mesh, size_t(&b - mesh.buffers.data()), b.skin.bones.size());
                skinned_ = skin_dirty_ = true;
            } else {
                set.skin_pos = up(b.skin_pos);
                set.skin_normal = up(b.skin_normal);
            }
        }
        if (b.color.size() >= 4) set.color = arena_.upload(gpu, b.color.data(), b.color.size() & ~size_t(3));
        if (adding_actor_ >= 0 && mesh.dynamic) {
            set.actor = adding_actor_;
            set.instances = 0;  // hidden until set_actor
            std::copy(mesh.model_cb.begin(), mesh.model_cb.end(), set.actor_constants.values.begin());
            actors_[size_t(adding_actor_)].sets.push_back(uint32_t(sets_.size()));
        }
        sets_.push_back(std::move(set));
    }
    profile_geometry.stop();

    auto& shared_textures = texture_cache_;
    auto& shared_roots = root_cache_;
    auto& shared_pipelines = pipeline_cache_;
    auto upload_texture = [&](TagHash tag, const Texture& texture) -> ComPtr<ID3D12Resource> {
        if (const auto found = shared_textures.find(tag.value); !tag.is_none() && found != shared_textures.end())
            return found->second;
        auto resource = gpu.texture(texture);
        if (!tag.is_none()) shared_textures.emplace(tag.value, resource);
        return resource;
    };
    auto upload_textures = [&](const auto& source, const StageResourceSources& sources, auto& destination) {
        ProfileScope profile_textures("add.texture_upload");
        for (const auto& [slot, texture] : source)
            destination[slot] = upload_texture(sources.textures.at(slot), *texture);
    };
    const size_t first_item = items_.size();
    std::string first_unsupported_part;
    for (auto& g : mesh.groups) {
        // The Compiler aura terminal contains the aura as translucent mesh parts.
        // It has no active encounter in the map viewer; retain its body and indicators.
        if (map_geometry_ && adding_actor_ < 0 && mesh.tag == AssetTag{0x80B0EE09, 0x80B3BFCC}.in(mesh.direct_tfx) &&
            g.ps_material.shader == AssetTag{0x80B0ED91, 0x80B3BF74}.in(mesh.direct_tfx)) continue;
      try {
        Item item;
        // Finish recorded copies before a failed strict validation destroys this item's assets.
        struct FlushFailedUpload {
            Gpu& gpu;
            Item& item;
            std::map<std::vector<uint64_t>, uint32_t>& cache;
            bool committed = false;
            ~FlushFailedUpload() {
                if (committed) return;
                // No flush: nothing recorded refers to this item's descriptors, and its textures
                // (and their staging) stay alive in the scene's texture cache or Gpu::keep_.
                if (item.srv_first != UINT32_MAX && item.owns_srv) {
                    gpu.srv().free(item.srv_first, kItemSrvs * item.srv_copies);
                    std::erase_if(cache, [&](const auto& entry) { return entry.second == item.srv_first; });
                }
            }
        } upload_guard{gpu, item, table_cache_};
        ProfileScope profile_setup("add.part_setup");
        item.part = g.part;
        item.dynamic = mesh.dynamic;
        item.buffers = set_base + g.buffers;
        if (mesh.decorator_decode && g.input_layout == 26)
            item.preview_instances = sets_.at(item.buffers).vbv[1].SizeInBytes / 16;
        for (const auto& [key, values] : g.own_cbuffers)
            item.own_cbvs.emplace_back(scope_root_parameter(key.first, key.second),
                                       upload_constants(gpu, values));
        for (const auto& [key, values] : g.own_cbuffers) item.own_regs.insert(key);
        item.cb0 = upload_constants(gpu, g.cb0);
        item.vs_cb0 = upload_constants(gpu, g.vs_cb0);
        item.vs_material = std::move(g.vs_material);
        item.ps_material = std::move(g.ps_material);
        std::vector<std::pair<uint32_t, const Texture*>> atlases;
        for (const auto* textures : {&g.textures, &g.ps_heap_textures})
            for (const auto& [slot, texture] : *textures)
                if (texture->tile_count > 1) atlases.emplace_back(slot, texture.get());
        if (!atlases.empty()) {
            const auto atlas_operands = tfx_animated_atlas_operands(item.ps_material.bytecode);
            for (const auto& operands : atlas_operands) {
                const auto binding = operands.texture_slot == AtlasOperands::kUnspecified && atlases.size() == 1
                    ? atlases.begin()
                    : std::ranges::find(atlases, operands.texture_slot, &decltype(atlases)::value_type::first);
                if (binding == atlases.end()) {
                    item.ps_atlases.clear();
                    break;
                }
                const auto& atlas = *binding->second;
                if (!std::ranges::all_of(atlas.tile_uv, [](float v) { return v > 0 && v <= 1; }))
                    throw UnsupportedMeshPart("Invalid animated texture atlas UVs");
                item.ps_atlases.push_back({operands, atlas.tile_uv, atlas.tile_count});
            }
        }
        item.vs_live = g.vs_live;
        item.ps_live = g.ps_live;
        item.technique = g.info.technique;
        item.scopes = std::move(g.scopes);
        item.vs_sources = std::move(g.vs_sources);
        item.ps_sources = std::move(g.ps_sources);
        upload_textures(g.textures, item.ps_sources, item.textures);
        upload_textures(g.vs_textures, item.vs_sources, item.vs_textures);
        const auto authored_view = [&](TagHash tag, const ExternStore::Tex& view, BindingKind kind) {
            const auto key = std::pair{tag.value, kind};
            auto cached = authored_heap_views_.find(key);
            if (cached == authored_heap_views_.end()) {
                const uint32_t descriptor = gpu.srv().alloc(1);
                try {
                    write_game_srv(dev, view, kind, gpu.srv().cpu(descriptor));
                    cached = authored_heap_views_.emplace(key, descriptor).first;
                } catch (...) {
                    gpu.srv().free(descriptor, 1);
                    throw;
                }
            }
            return cached->second;
        };
        // Bindless terrain PS uses its own b11 (the VS has offset and UV at b11).
        // Its second vector is the same per-group dye texture as legacy PS t14.
        if (item.ps_material.direct && item.own_regs.contains({ShaderStage::Vertex, 11}) &&
            item.textures.contains(14)) {
            const auto tag = item.ps_sources.textures.at(14);
            const ExternStore::Tex view{item.textures.at(14).Get()};
            std::vector<float4> values(4);
            values[1][0] = std::bit_cast<float>(authored_view(tag, view, BindingKind::Texture2D));
            item.own_cbvs.emplace_back(scope_root_parameter(ShaderStage::Pixel, 11), upload_constants(gpu, values));
            item.own_regs.insert({ShaderStage::Pixel, 11});
        }
        const auto bind_authored_views = [&](const TechniqueStage& stage, const auto& textures, auto& views) {
            for (const auto& write : stage.heap_writes) {
                if (write.external || write.kind == TfxHeapKind::Sampler) continue;
                if (write.kind != TfxHeapKind::Texture)
                    throw UnsupportedMeshPart("Authored material UAV has no writable producer");
                const auto tag = stage.heap_resources.at(write.index);
                const auto resource = upload_texture(tag, *textures.at(write.index));
                const ExternStore::Tex view{resource.Get()};
                const auto kind = game_heap_kind(view, write.view_type, false);
                views[write.reg] = authored_view(tag, view, kind);
            }
        };
        bind_authored_views(item.vs_material, g.vs_heap_textures, item.vs_heap_views);
        bind_authored_views(item.ps_material, g.ps_heap_textures, item.ps_heap_views);
        const auto vs_reflection = reflect(g.info.vs, g.vs);
        const auto ps_reflection = reflect(g.info.ps, g.ps);
        for (auto [reflection, registers] : {std::pair{vs_reflection.get(), &item.vs_cbvs}, std::pair{ps_reflection.get(), &item.ps_cbvs}}) {
            for (const auto& binding : reflection->bindings) {
                if (binding.space != 0) throw UnsupportedMeshPart("Original material register space is unsupported");
                if (binding.type == BindingType::Cbv) {
                    if (binding.upper != binding.lower || binding.upper > 13) throw UnsupportedMeshPart("Original material cbuffer range is unsupported");
                    registers->push_back(binding.lower);
                }
            }
        }
        const bool direct = item.ps_material.direct || item.vs_material.direct;
        item.heap_chunk = direct && !mesh.dynamic && !mesh.projected_decals && shader_uses_direct_heap(g.vs);
        if (item.heap_chunk) {
            auto& set = sets_.at(item.buffers);
            if (!set.heap_model_cb) {
                // Both the view and the chunk record are immutable until this mesh is released.
                const uint32_t descriptor = gpu.srv().alloc(1);
                try {
                    const ExternStore::Tex view{set.t2.resource.Get(), DXGI_FORMAT_UNKNOWN, 0,
                                                UINT(set.t2.size / 4), set.t2.offset / 4};
                    write_game_srv(dev, view, BindingKind::RawBuffer, gpu.srv().cpu(descriptor));
                    std::vector<float4> constants(16);
                    constants[14][0] = std::bit_cast<float>(descriptor);
                    set.heap_model_cb = upload_constants(gpu, constants);
                    set.heap_model_srv = descriptor;
                } catch (...) {
                    gpu.srv().free(descriptor, 1);
                    throw;
                }
            }
        }

        if (direct) {
            for (const auto& [reg, sampler] : g.vs_heap_samplers) item.vs_heap_samplers[reg] = game_sampler_index(gpu, sampler);
            for (const auto& [reg, sampler] : g.ps_heap_samplers) item.ps_heap_samplers[reg] = game_sampler_index(gpu, sampler);
        }
        const auto freeze_authored_material = [&](TechniqueStage& stage, const auto& views, const auto& samplers,
                                                  const std::vector<float4>& initial, GpuBuffer& buffer) {
            if (stage.heap_writes.empty() || !stage.bytecode.empty() ||
                std::ranges::any_of(stage.heap_writes, &TfxHeapWrite::external)) return;
            auto constants = initial;
            for (const auto& write : stage.heap_writes) {
                const uint32_t descriptor = write.kind == TfxHeapKind::Sampler ? samplers.at(write.reg) : views.at(write.reg);
                if (write.reg >= constants.size()) constants.resize(size_t(write.reg) + 1);
                constants[write.reg][0] = std::bit_cast<float>(descriptor);
            }
            buffer = upload_constants(gpu, constants);
            stage.heap_writes.clear();
        };
        freeze_authored_material(item.vs_material, item.vs_heap_views, item.vs_heap_samplers, g.vs_cb0, item.vs_cb0);
        freeze_authored_material(item.ps_material, item.ps_heap_views, item.ps_heap_samplers, g.cb0, item.cb0);
        const auto& ps_kinds = ps_reflection->kinds;
        const auto& vs_kinds = vs_reflection->kinds;
        const auto grid_scope = item.ps_sources.cbuffer_scopes.find(3);
        item.light_grid = g.stage == kStageTransparent && item.scopes &&
            grid_scope != item.ps_sources.cbuffer_scopes.end() &&
            std::find(item.ps_cbvs.begin(), item.ps_cbvs.end(), 3u) != item.ps_cbvs.end() &&
            std::any_of(item.scopes->begin(), item.scopes->end(), [&](const Scope& scope) {
                return scope.tag == grid_scope->second && scope.name == "player_centered_cascaded_grid";
            });
        const auto advanced_cube = [&](uint32_t slot, BindingKind kind) {
            return item.light_grid && (slot == 26 || slot == 27) && kind == BindingKind::TextureCube &&
                std::find(item.ps_cbvs.begin(), item.ps_cbvs.end(), 8u) != item.ps_cbvs.end();
        };
        for (const uint32_t slot : {26u, 27u})
            if (const auto cube = ps_kinds.find(slot); cube != ps_kinds.end() && advanced_cube(slot, cube->second) &&
                !item.textures.contains(slot))
                item.ps_sources.extern_textures.try_emplace(slot,
                    TfxExternTexture{slot, ext::Transparent, uint8_t((0xE0 + 8 * (slot - 26)) / 8)});
        const auto cube = ps_kinds.find(26);
        const auto cube2 = ps_kinds.find(27);
        const auto cube_source = item.ps_sources.extern_textures.find(26);
        const auto advanced_scope = item.ps_sources.cbuffer_scopes.find(8);
        item.object_reflection = g.stage == kStageTransparent && cube != ps_kinds.end() && cube->second == BindingKind::TextureCube &&
            (cube2 == ps_kinds.end() || (cube2->second == BindingKind::TextureCube && !item.textures.contains(27))) &&
            !item.textures.contains(26) && !item.own_regs.contains({ShaderStage::Pixel, 8}) &&
            cube_source != item.ps_sources.extern_textures.end() && cube_source->second.extern_id == ext::Transparent &&
            cube_source->second.offset == 0xE0 / 8 && item.scopes && advanced_scope != item.ps_sources.cbuffer_scopes.end() &&
            std::ranges::find(item.ps_cbvs, 8u) != item.ps_cbvs.end() &&
            std::ranges::any_of(*item.scopes, [&](const Scope& scope) {
                return scope.tag == advanced_scope->second && scope.name == "transparent_advanced";
            });
        // Diagnostics: NIM_TECH_EXTERNS=TAG prints the extern texture sources of that technique.
        if (const char* e = std::getenv("NIM_TECH_EXTERNS"); e && std::strstr(e, g.info.technique.str().c_str()))
            for (const auto* src : {&item.ps_sources.extern_textures, &item.vs_sources.extern_textures})
                for (const auto& [slot, t] : *src)
                    std::fprintf(stderr, "%s %s t%u = extern %u +0x%X\n", g.info.technique.str().c_str(),
                                 src == &item.ps_sources.extern_textures ? "PS" : "VS", slot, unsigned(t.extern_id), unsigned(t.offset * 8));
        profile_setup.stop();
        ProfileScope profile_root("add.root_signature");
        const uint64_t root_key = g.info.technique.value | (uint64_t(mesh.dynamic) << 32) | (uint64_t(item.object_reflection) << 33);
        auto& root = shared_roots[root_key];
        if (!root) root = make_gbuffer_root_signature(dev, mesh.dynamic, g.vs_samplers, g.ps_samplers, item.object_reflection, direct);
        item.root_sig = root;
        profile_root.stop();
        ProfileScope profile_validate("add.validate_table");
        item.ps_kinds = ps_kinds;
        item.vs_kinds = vs_kinds;
        auto kind_of = [](const std::map<uint32_t, BindingKind>& m, uint32_t r) {
            auto f = m.find(r);
            return f == m.end() ? BindingKind::Texture2D : f->second;
        };
        // Reject missing resources before allocating per-draw descriptor rings.
        for (const auto& [slot, kind] : ps_kinds)
            if (!item.textures.contains(slot) && !item.ps_sources.extern_textures.contains(slot) && !advanced_cube(slot, kind))
                throw UnsupportedMeshPart(std::format("{}: missing original PS texture t{} (shared game producer not ported)", item.technique.str(), slot));
        for (auto [stage, sources, registers] : {std::tuple{ShaderStage::Vertex, &item.vs_sources, &item.vs_cbvs},
                                               std::tuple{ShaderStage::Pixel, &item.ps_sources, &item.ps_cbvs}}) {
            for (const auto reg : *registers) {
                if (reg == 0 || item.own_regs.contains({stage, reg}) || (item.heap_chunk && stage == ShaderStage::Vertex && reg == 1)) continue;
                const auto source = sources->cbuffer_scopes.find(reg);
                if (source == sources->cbuffer_scopes.end() || !item.scopes ||
                    std::none_of(item.scopes->begin(), item.scopes->end(), [&](const Scope& scope) { return scope.tag == source->second; }))
                    throw UnsupportedMeshPart(std::format("{}: no original shared scope b{}", item.technique.str(), reg));
            }
        }
        const auto& source_buffers = sets_.at(item.buffers);
        // Rigid models with no colour stream can clamp the authored vertex-colour lookup to
        // element zero. Supply the same-engine default vertex colour only for that typed slot.
        auto neutral_vertex_color = [&](uint32_t slot, BindingKind kind) {
            if (kind != BindingKind::TypedBuffer) return false;
            if (!mesh.dynamic) return slot == 0 || slot == 1;
            return slot == 0 && mesh.model_cb[4][3] == 0;
        };
        for (const auto& [slot, kind] : vs_kinds) {
            const bool color = kind == BindingKind::TypedBuffer && (slot == 0 || slot == 1) &&
                               (source_buffers.color || neutral_vertex_color(slot, kind));
            const bool skin = mesh.dynamic && slot >= 2 && slot <= 4 && source_buffers.skin_pos;
            const bool instance_data = !mesh.dynamic && slot == 2;  // the mesh's own t2, a root SRV
            if (!item.vs_textures.contains(slot) && !item.vs_sources.extern_textures.contains(slot) && !color && !skin &&
                !instance_data)
                throw UnsupportedMeshPart(std::format("{}: missing original VS resource t{}", item.technique.str(), slot));
        }
        // A descriptor referenced by an in-flight command list must not be rewritten.
        const bool rebinds = std::any_of(item.ps_sources.extern_textures.begin(), item.ps_sources.extern_textures.end(),
                                         [&](const auto& e) { return ps_kinds.contains(e.first); }) ||
                             std::any_of(item.vs_sources.extern_textures.begin(), item.vs_sources.extern_textures.end(),
                                         [&](const auto& e) { return vs_kinds.contains(e.first); });
        // Extern views use a ring even when a static part owns the table.
        item.srv_copies = rebinds ? kSrvCopies : 1;
        // Static parts with the same views and extern sources share one table or ring.
        std::vector<uint64_t> table_key;
        if (!mesh.dynamic) {
            for (const auto* src : {&item.ps_sources.extern_textures, &item.vs_sources.extern_textures}) {
                table_key.push_back(0xFFFFFFFFull);
                for (const auto& [slot, e] : *src) table_key.push_back(uint64_t(slot) << 16 | uint64_t(e.extern_id) << 8 | e.offset);
            }
            for (UINT s = 0; s < kPsSrvs; ++s) {
                auto f = item.textures.find(s);
                table_key.push_back(uint64_t(reinterpret_cast<uintptr_t>(f != item.textures.end() ? f->second.Get() : nullptr)));
                table_key.push_back(uint64_t(kind_of(ps_kinds, s)));
            }
            for (UINT s = 0; s < kVsSrvs; ++s) {
                auto f = item.vs_textures.find(s);
                table_key.push_back(uint64_t(reinterpret_cast<uintptr_t>(f != item.vs_textures.end() ? f->second.Get() : nullptr)));
                table_key.push_back(uint64_t(kind_of(vs_kinds, s)));
            }
            if (auto shared = table_cache_.find(table_key); shared != table_cache_.end()) {
                item.srv_first = shared->second;
                item.owns_srv = false;
            }
        }
        profile_validate.stop();
        ProfileScope profile_descriptors("add.descriptors");
        if (item.owns_srv) {
            item.srv_first = gpu.srv().alloc(kItemSrvs * item.srv_copies);
            if (!table_key.empty()) table_cache_.emplace(table_key, item.srv_first);
        }
        for (uint32_t copy = 0; item.owns_srv && copy < item.srv_copies; ++copy) {
            const uint32_t srv_first = item.srv_first + copy * kItemSrvs;
            for (UINT s = 0; s < kPsSrvs; ++s) {
                auto f = item.textures.find(s);
                const BindingKind k = kind_of(ps_kinds, s);
                if (f == item.textures.end() && ps_kinds.contains(s) && !item.ps_sources.extern_textures.contains(s) && !advanced_cube(s, k))
                    throw UnsupportedMeshPart(std::format("{}: missing original PS texture t{} (shared game producer not ported)", item.technique.str(), s));
                create_texture_srv(dev, f != item.textures.end() ? f->second.Get() : nullptr, k, gpu.srv().cpu(srv_first + s));
            }
            // VS t0-t15: the stage's own textures, else (dynamic models) t0 vertex colour and t2-t4 the
            // skinning streams. Undeclared table holes have null descriptors.
            const BufferSet& bs = sets_.at(item.buffers);
            for (UINT s = 0; s < kVsSrvs; ++s) {
                const auto h = gpu.srv().cpu(srv_first + kPsSrvs + s);
                const BindingKind k = kind_of(vs_kinds, s);
                if (auto f = item.vs_textures.find(s); f != item.vs_textures.end()) {
                    create_texture_srv(dev, f->second.Get(), k, h);
                } else if ((s == 0 || s == 1) && k == BindingKind::TypedBuffer && bs.color) {
                    create_buffer_srv(dev, bs.color, DXGI_FORMAT_R8G8B8A8_UNORM, h);
                } else if (vs_kinds.contains(s) && !item.vs_sources.extern_textures.contains(s) && neutral_vertex_color(s, k)) {
                    // Dynamic models: white (same-engine neutral). Map statics: zero, which the
                    // panel materials read as "not masked" (Marathon Deck's glowing walls, 3.125).
                    auto& neutral = mesh.dynamic ? white_color_ : zero_color_;
                    if (!neutral) {
                        const uint32_t value = mesh.dynamic ? 0xFFFFFFFFu : 0u;
                        neutral = arena_.upload(gpu, &value, 4);
                    }
                    create_buffer_srv(dev, neutral.resource.Get(), DXGI_FORMAT_R8G8B8A8_UNORM, 1, h, neutral.offset / 4);
                    if (material_externs_)
                        material_externs_->note_estimate(std::format("{} VS t{} vertex colour = {}", item.technique.str(), s, mesh.dynamic ? "white" : "0"),
                            mesh.dynamic ? "no authored vertex-colour stream; shader indexes element 0; same-engine neutral colour"
                                         : "static mesh has no colour stream; engine default buffer not decoded; 0 matches the game's lit panel walls");
                } else if (mesh.dynamic && s >= 2 && s <= 4 && bs.skin_pos) {
                    ID3D12Resource* r = s == 3 ? bs.skin_normal.Get() : bs.skin_pos.Get();
                    create_buffer_srv(dev, r, DXGI_FORMAT_R32_UINT, UINT(r->GetDesc().Width / 4), h);
                } else {
                    if (vs_kinds.contains(s) && !item.vs_sources.extern_textures.contains(s) && (mesh.dynamic || s != 2))
                        throw UnsupportedMeshPart(std::format("{}: missing original VS resource t{}", item.technique.str(), s));
                    create_texture_srv(dev, nullptr, k, h);
                }
            }

        }
        profile_descriptors.stop();


        // Input layout straight from the game's vertex layout table.
        ProfileScope profile_layout("add.input_layout");
        std::vector<D3D12_INPUT_ELEMENT_DESC> ied;
        const auto& vs_inputs = vs_reflection->inputs;
        for (const auto& e : layouts.at(g.input_layout)) {
            D3D12_INPUT_ELEMENT_DESC d{};
            if (e.buffer >= 4 || sets_.at(item.buffers).vbv[e.buffer].BufferLocation == 0) {
                if (std::ranges::any_of(vs_inputs, [&](const auto& input) {
                    return !input.never_read && input.index == e.semantic_index && _stricmp(e.semantic, input.semantic.c_str()) == 0;
                })) throw UnsupportedMeshPart(std::format("{}: missing original vertex stream {}", item.technique.str(), e.buffer));
                continue;
            }
            d.SemanticName = e.semantic;
            d.SemanticIndex = e.semantic_index;
            d.Format = DXGI_FORMAT(e.dxgi_format);
            d.InputSlot = e.buffer;
            d.AlignedByteOffset = D3D12_APPEND_ALIGNED_ELEMENT;
            d.InputSlotClass = e.instanced ? D3D12_INPUT_CLASSIFICATION_PER_INSTANCE_DATA : D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA;
            d.InstanceDataStepRate = e.instanced ? 1 : 0;
            ied.push_back(d);
        }
        for (const auto& input : vs_inputs) {
            const bool found = std::any_of(ied.begin(), ied.end(), [&](const auto& desc) {
                return desc.SemanticIndex == input.index && _stricmp(desc.SemanticName, input.semantic.c_str()) == 0;
            });
            if (found) continue;
            if (input.never_read && input.component_type >= 1 && input.component_type <= 3) {
                // D3D12 still requires a declaration for an unread DXIL input. Alias bytes
                // within an authored vertex stream; the shader never fetches this attribute.
                constexpr DXGI_FORMAT formats[3][4] = {
                    {DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32G32_UINT, DXGI_FORMAT_R32G32B32_UINT, DXGI_FORMAT_R32G32B32A32_UINT},
                    {DXGI_FORMAT_R32_SINT, DXGI_FORMAT_R32G32_SINT, DXGI_FORMAT_R32G32B32_SINT, DXGI_FORMAT_R32G32B32A32_SINT},
                    {DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32G32_FLOAT, DXGI_FORMAT_R32G32B32_FLOAT, DXGI_FORMAT_R32G32B32A32_FLOAT}};
                const auto& buffers = sets_[item.buffers].vbv;
                const auto source = std::find_if(ied.begin(), ied.end(), [&](const auto& desc) {
                    return desc.InputSlotClass == D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA &&
                        buffers[desc.InputSlot].StrideInBytes >= 4;
                });
                if (source != ied.end()) {
                    const auto slot = source->InputSlot;
                    const uint32_t lanes = std::min<uint32_t>(std::bit_width(input.component_mask), buffers[slot].StrideInBytes / 4);
                    ied.push_back({input.semantic.c_str(), input.index, formats[input.component_type - 1][lanes - 1],
                                   slot, 0, D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0});
                    continue;
                }
            }
            throw UnsupportedMeshPart(std::format("{}: original vertex layout {} lacks {}{}", item.technique.str(),
                                                  g.input_layout, input.semantic, input.index));
        }
        profile_layout.stop();
        ProfileScope profile_state("add.pipeline_desc");
        item.stage = g.stage;
        item.lod_mask = g.lod_mask;
        const bool transparent = g.stage == kStageTransparent;
        const bool distortion = g.stage == kStageDistortion;
        if (transparent && dynamic_ && g.blend == 8 && mesh.radius >= 10) {
            item.preview_sky_weights = sky_visibility_weights(item.vs_material.bytecode);
            if (item.preview_sky_weights[0])
                material_externs_->note_estimate("standalone sky layer: visibility weights set to 1",
                                                 "the original vertex shader suppresses the layer until map channels activate it");
        }
        item.decal_volume = g.decal_volume;
        const bool projected = g.stage == kStageProjectedDecal;
        const bool decal = g.stage == kStageDecal || projected;
        const bool authored_shadow = g.stage == kStageShadow;
        const auto& outputs = ps_reflection->outputs;
        const bool motion = std::any_of(outputs.begin(), outputs.end(), [](const auto& output) {
            return _stricmp(output.semantic.c_str(), "SV_Target") == 0 && output.index == 4 && !output.never_written;
        });
        D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = item.root_sig.Get();
        pd.VS = {g.vs.data(), g.vs.size()};
        pd.PS = {g.ps.data(), g.ps.size()};
        pd.GS = {g.bake_gs.data(), g.bake_gs.size()};
        // G-buffer decals blend into some targets and leave the others alone (their state masks them).
        bool blended = false;
        if (transparent) {
            constexpr int pass_blend = 8;
            const int blend = g.blend < 0 ? pass_blend : g.blend;
            if (blend >= int(std::size(kBlendStates)))
                throw UnsupportedMeshPart(std::format("Missing original transparent blend state {}", blend));
            if (g.blend < 0)
                material_externs_->note_estimate("transparent pass blend state 8 for techniques which inherit it",
                                                 "same-engine transparent pass default; using the installed blend table");
            pd.BlendState.IndependentBlendEnable = TRUE;
            pd.BlendState.RenderTarget[0] = blend_desc(blend);
            pd.BlendState.RenderTarget[4] = blend_desc(blend, 4);  // original motion blend / coverage
            if (!motion) pd.BlendState.RenderTarget[4].RenderTargetWriteMask = 0;
        }
        else if (distortion) {
            pd.BlendState.RenderTarget[0] = blend_desc(g.blend < 0 ? 8 : g.blend);
        } else if (g.blend >= 0) {
            pd.BlendState.IndependentBlendEnable = TRUE;
            for (int r = 0; r < 4; ++r) {
                pd.BlendState.RenderTarget[r] = blend_desc(g.blend, r);
                blended |= pd.BlendState.RenderTarget[r].BlendEnable || pd.BlendState.RenderTarget[r].RenderTargetWriteMask != 0xF;
            }
        } else pd.BlendState.RenderTarget[0].RenderTargetWriteMask = 0xF;
        item.blended = blended;
        pd.SampleMask = UINT_MAX;
        pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
        pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
        // Techniques without a rasterizer state byte (99.98% of Marathon Deck's static groups) use the
        // pass default, one-sided. The engine's front faces are counter-clockwise in D3D terms: culling
        // that side's opposite keeps Outpost's standard view within 2,766 px of two-sided drawing, while
        // culling the other side removes 850k px. Drawing both sides made the back faces of thin
        // panels Z-fight with the front. Explicit states (index 1: 22 groups) stay two-sided (推定).
        if (!authored_shadow && !projected) {
            if (g.raster < 0) pd.RasterizerState.CullMode = D3D12_CULL_MODE_FRONT;
            else
                material_externs_->note_estimate(std::format("rasterizer state {} drawn two-sided", g.raster),
                                                 "the engine's rasterizer state table is not decoded");
            if (g.raster < 0)
                material_externs_->note_estimate("default rasterizer state: one-sided, counter-clockwise front faces",
                                                 "matched against two-sided drawing on Outpost and an enemy model");
        }
        pd.RasterizerState.DepthClipEnable = TRUE;
        pd.DepthStencilState.DepthEnable = TRUE;
        pd.DepthStencilState.DepthWriteMask = (decal ? !standalone_decal_ : transparent || distortion || blended)
            ? D3D12_DEPTH_WRITE_MASK_ZERO : D3D12_DEPTH_WRITE_MASK_ALL;
        pd.DepthStencilState.DepthFunc = transparent || distortion || blended || decal ? D3D12_COMPARISON_FUNC_GREATER_EQUAL : D3D12_COMPARISON_FUNC_GREATER;
        if (projected) {
            pd.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
            pd.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS_EQUAL;
        }
        pd.InputLayout = {ied.data(), UINT(ied.size())};
        pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
        // Strips restart at the all-ones index.
        if (g.part.primitive_type == 5)
            pd.IBStripCutValue = mesh.buffers.at(g.buffers).ib.is_32bit ? D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFFFFFF
                                                                       : D3D12_INDEX_BUFFER_STRIP_CUT_VALUE_0xFFFF;
        // SV_Target4 is the motion vector. Slots 1..3 are null RTVs with writes disabled.
        pd.NumRenderTargets = authored_shadow ? 0 : transparent ? 5 : distortion ? 1 : 4;
        for (UINT r = 0; r < pd.NumRenderTargets; ++r) pd.RTVFormats[r] = transparent ? DXGI_FORMAT_R16G16B16A16_FLOAT : distortion ? DXGI_FORMAT_R8G8B8A8_UNORM : GBuffer::kFormats[r];
        for (const auto& output : outputs)
            // Depth-only shadow shaders may export a constant colour after alpha clipping.
            if (!authored_shadow && _stricmp(output.semantic.c_str(), "SV_Target") == 0 && output.index >= pd.NumRenderTargets)
                throw UnsupportedMeshPart(std::format("{}: original PS writes SV_Target{}; original pass attachments must be reconstructed",
                    item.technique.str(), output.index));
        pd.DSVFormat = authored_shadow ? DXGI_FORMAT_D32_FLOAT : GBuffer::kDepthFormat;
        const bool armour_marking = g.armour_marking;
        if (authored_shadow) {
            pd.RasterizerState.DepthBias = -16;
            pd.RasterizerState.SlopeScaledDepthBias = -2;
            pd.RasterizerState.DepthBiasClamp = -0.01f;
        } else if (decal && !projected && !standalone_decal_) {
            // Authored mesh decals sit on quantized copies of the base surface.
            // Reverse Z: pull only this read-only pass forward, never the base or volume decals.
            pd.RasterizerState.DepthBias = 64;
            pd.RasterizerState.SlopeScaledDepthBias = 1.0f;
            pd.RasterizerState.DepthBiasClamp = 0.000005f;
            material_externs_->note_estimate("mesh decal: positive reverse-Z depth bias",
                                             "coincident opaque and decal triangles, original pass bias unknown");
        } else if (armour_marking) {
            // This cutout shader draws lettering on skinned armour in the opaque pass.
            // Let it win over the surface it sits on after the two meshes are skinned.
            pd.RasterizerState.DepthBias = 4;
            pd.RasterizerState.SlopeScaledDepthBias = 0.5f;
            pd.RasterizerState.DepthBiasClamp = 0.000005f;
            material_externs_->note_estimate("UESC armour markings: small positive depth bias",
                                             "the game draws thin cutouts over the same skinned armour surface");
        }
        pd.SampleDesc.Count = 1;
        const auto pipeline_key = std::tuple{root_key, g.input_layout, g.stage, g.part.primitive_type,
                                             mesh.buffers.at(g.buffers).ib.is_32bit, armour_marking};
        profile_state.stop();
        ProfileScope profile_pso("add.pso");
        HRESULT pipeline_hr = S_OK;
        PipelineFuture pso_future, shadow_future;
        // The driver compiles the original DXIL on a pool thread (not the streaming UI thread); draws
        // wait for it in resolve_pipelines(). The job owns copies of everything the desc points to.
        auto compile = [&](const D3D12_GRAPHICS_PIPELINE_STATE_DESC& desc, std::string context) {
            auto job = std::make_shared<PipelineJob>();
            job->desc = desc;
            job->root = item.root_sig;
            job->vs.assign(g.vs.begin(), g.vs.end());
            job->ps.assign(g.ps.begin(), g.ps.end());
            job->elements.assign(ied.begin(), ied.end());
            for (const auto& e : job->elements) job->names.emplace_back(e.SemanticName);
            for (size_t i = 0; i < job->elements.size(); ++i) job->elements[i].SemanticName = job->names[i].c_str();
            job->desc.pRootSignature = job->root.Get();
            job->desc.VS = {job->vs.data(), job->vs.size()};
            job->desc.PS = {job->ps.data(), job->ps.size()};
            if (desc.GS.BytecodeLength) job->gs.assign(g.bake_gs.begin(), g.bake_gs.end());  // texture-space bakes only
            job->desc.GS = {job->gs.data(), job->gs.size()};
            job->desc.InputLayout = {job->elements.data(), UINT(job->elements.size())};
            job->context = std::move(context);
            ComPtr<ID3D12Device> device(dev);
            return std::async(std::launch::async, [device, job]() -> PipelineResult {
                ProfileScope profile_create("add.pso.create");
                PipelineResult r;
                r.hr = device->CreateGraphicsPipelineState(&job->desc, IID_PPV_ARGS(&r.pso));
                if (FAILED(r.hr)) r.error = std::format("CreateGraphicsPipelineState (game DXIL) failed (hr=0x{:08X}); {}", uint32_t(r.hr), job->context);
                return r;
            }).share();
        };
        auto layout_context = [&] {
            std::string vs_in, layout;
            for (const auto& in : vs_inputs) vs_in += std::format(" {}{}", in.semantic, in.index);
            for (const auto& d : ied) layout += std::format(" {}{}@{}", d.SemanticName, d.SemanticIndex, d.InputSlot);
            return std::format("VS in:{}; layout {}:{}", vs_in, g.input_layout, layout);
        };
        if (!g.bake_gs.empty()) {
            pso_future = compile(pd, layout_context());  // its own PSO, never shared
        } else if (auto existing = shared_pipelines.find(pipeline_key); existing != shared_pipelines.end()) {
            pso_future = existing->second;
        } else {
            pso_future = compile(pd, layout_context());
            shared_pipelines.emplace(pipeline_key, pso_future);
        }
        if (const HRESULT hr = pipeline_hr; FAILED(hr)) {
            std::string vs_in, layout;
            for (const auto& in : vs_inputs) vs_in += std::format(" {}{}", in.semantic, in.index);
            for (const auto& d : ied) layout += std::format(" {}{}@{}", d.SemanticName, d.SemanticIndex, d.InputSlot);
            auto binds = [](std::span<const uint8_t> code) {
                std::string o;
                if (code.empty()) return o;
                for (const auto& b : shader_bindings(code))
                    o += std::format(" {}{}-{}/s{}k{}", "?scbu"[int(b.type)], b.lower, b.upper, b.space, int(b.kind));
                return o;
            };
            layout += "; VS binds" + binds(g.vs) + "; PS binds" + binds(g.ps);
            if (hr == E_INVALIDARG) throw UnsupportedMeshPart(std::format("CreateGraphicsPipelineState (game DXIL) failed (hr=0x{:08X}); VS in:{}; layout {}:{}",
                                                 uint32_t(hr), vs_in, g.input_layout, layout));
            check_hr(hr, "CreateGraphicsPipelineState (game DXIL)");
        }
        profile_pso.stop();

        if (authored_shadow) {
            item.shadow_pso = item.pso;
            shadow_future = pso_future;
        } else if (!transparent && !distortion && !decal && sky_order.empty()) {
            // Sun shadow: the same VS / PS (alpha-tested parts still clip) with no colour targets,
            // and a slope bias against acne (reversed depth: toward 0).
            const auto shadow_key = std::tuple{root_key, g.input_layout, uint8_t(0xF0), g.part.primitive_type,
                                               mesh.buffers.at(g.buffers).ib.is_32bit, false};
            if (auto existing = shared_pipelines.find(shadow_key); existing != shared_pipelines.end()) shadow_future = existing->second;
            else {
                D3D12_GRAPHICS_PIPELINE_STATE_DESC sd = pd;
                sd.GS = {};
                sd.DSVFormat = DXGI_FORMAT_D32_FLOAT;  // the sun's separate depth-only target
                sd.NumRenderTargets = 0;
                for (auto& f : sd.RTVFormats) f = DXGI_FORMAT_UNKNOWN;
                sd.BlendState.RenderTarget[0].RenderTargetWriteMask = 0;
                sd.RasterizerState.DepthBias = -16;
                sd.RasterizerState.SlopeScaledDepthBias = -2.0f;
                sd.RasterizerState.DepthBiasClamp = -0.01f;
                shadow_future = compile(sd, "sun shadow variant; " + layout_context());
                shared_pipelines.emplace(shadow_key, shadow_future);
            }
        }
        if (transparent && cull != UINT32_MAX) cull_groups_[cull].has_transparency = true;
        items_.push_back(std::move(item));
        direct_materials_ |= direct;
        upload_guard.committed = true;
        if (pso_future.valid()) pending_pipelines_.push_back({items_.size() - 1, false, pso_future});
        if (shadow_future.valid()) pending_pipelines_.push_back({items_.size() - 1, true, shadow_future});
        if (transparent) transparent_items_.push_back(items_.size() - 1);
        else if (distortion) distortion_items_.push_back(items_.size() - 1);
        else if (projected) projected_decal_items_.push_back(items_.size() - 1);
        else if (decal) decal_items_.push_back(items_.size() - 1);
        else if (cull == UINT32_MAX && !authored_shadow) uncullable_opaque_.push_back(items_.size() - 1);
        if (!authored_shadow) info_.push_back(std::move(g.info));
      } catch (const UnsupportedMeshPart& ex) {
        if (!mesh.dynamic && g.stage == 0) throw;
        if (first_unsupported_part.empty()) first_unsupported_part = ex.what();
        notes_.push_back(std::format("{} part {}: {}", mesh.tag.str(), g.info.part, ex.what()));
      }
    }
    if (std::none_of(items_.begin() + first_item, items_.end(), [](const Item& item) { return item.stage != kStageShadow; }))
        throw std::runtime_error(first_unsupported_part.empty() ? "mesh has no drawable parts" : first_unsupported_part);
    if (cull != UINT32_MAX) {
        auto& group = cull_groups_[cull];
        group.end_item = items_.size();
        if (!group.dynamic) {
            // A translucent layer may only have one authored LOD while the opaque mesh has four.
            // Keep that layer at the nearest level actually supplied for its own stage.
            std::array<uint8_t, 5> stage_levels{};
            for (size_t i = group.first_item; i < group.end_item; ++i)
                stage_levels[stage_slot(items_[i].stage)] |= items_[i].lod_mask;
            group.levels = stage_levels[0] | stage_levels[1] | stage_levels[3] | stage_levels[4];
            group.authored_shadow = stage_levels[2] != 0;
            for (size_t i = group.first_item; i < group.end_item; ++i) {
                auto& item = items_[i];
                const auto available = stage_levels[stage_slot(item.stage)];
                const auto authored = item.lod_mask;
                for (int level = 0; level < 8; ++level) {
                    if (available & (1u << level)) continue;
                    int nearest = level;
                    while (nearest > 0 && !(available & (1u << nearest))) --nearest;
                    while (nearest < 7 && !(available & (1u << nearest))) ++nearest;
                    if (authored & (1u << nearest)) item.lod_mask |= uint8_t(1u << level);
                }
            }
        }
    }
}

namespace {
// Freeing a prepared mesh's CPU copies (vertex, index and texture bytes) costs as much as adding
// it to the scene; a background thread frees them while loading continues.
class PreparedRetirer {
public:
    static PreparedRetirer& instance() {
        static PreparedRetirer r;
        return r;
    }
    void retire(PreparedMesh&& mesh) {
        auto owned = std::make_unique<PreparedMesh>(std::move(mesh));
        {
            std::lock_guard lock(mutex_);
            queue_.push_back(std::move(owned));
        }
        wake_.notify_one();
    }
    ~PreparedRetirer() {
        {
            std::lock_guard lock(mutex_);
            stop_ = true;
        }
        wake_.notify_one();
        if (thread_.joinable()) thread_.join();
    }

private:
    PreparedRetirer() : thread_([this] { loop(); }) {}
    void loop() {
        std::unique_lock lock(mutex_);
        for (;;) {
            wake_.wait(lock, [&] { return stop_ || !queue_.empty(); });
            if (queue_.empty() && stop_) return;
            auto batch = std::move(queue_);
            queue_.clear();
            lock.unlock();
            batch.clear();
            lock.lock();
        }
    }
    std::mutex mutex_;
    std::condition_variable wake_;
    std::vector<std::unique_ptr<PreparedMesh>> queue_;
    bool stop_ = false;
    std::thread thread_;
};
}  // namespace

void StaticMeshScene::retire_prepared(PreparedMesh&& mesh) { PreparedRetirer::instance().retire(std::move(mesh)); }

struct StaticMeshScene::MaterialScratch {
    struct Job {
        size_t item;
        bool vs;
        ChannelContext channels;
        float4 origin_storage{0, 0, 0, 1};
        bool origin = false;
        std::string error;
    };
    struct Chunk {
        std::vector<std::string> notes;
        std::vector<std::tuple<size_t, bool, uint64_t, bool>> requests;
        std::vector<size_t> placements;
        std::vector<std::pair<uint32_t, std::string>> table_errors;
    };
    std::vector<Chunk> chunks;
    std::vector<std::atomic<uint32_t>> table_stamps;
    uint32_t epoch = 0;
    std::vector<std::atomic<uint64_t>> scope_ready;
    std::vector<Job> jobs;
    MaterialJobIndex pending;
    std::vector<std::tuple<size_t, bool, size_t>> job_users;
    std::vector<D3D12_GPU_VIRTUAL_ADDRESS> job_addresses;
};

StaticMeshScene::StaticMeshScene() = default;
StaticMeshScene::~StaticMeshScene() = default;

void StaticMeshScene::update_materials(Gpu& gpu, uint32_t w, uint32_t h, const ViewMatrices& vm, uint8_t render_stage,
                                       const ExternStore* frame_inputs, bool shadow) {
    srv_frame_ = frame_table_copy(gpu);
    if (!material_externs_) return;
    if (shadow) resolve_pipelines();
    auto& ext = *material_externs_;
    if (!map_geometry_) for (auto& set : sets_) {
        if (!set.preview_skin_cb) continue;
        const auto upload = gpu.dynamic(sizeof(PlacementConstants));
        std::memcpy(upload.cpu, set.preview_skin_cb.get(), sizeof(PlacementConstants));
        set.object_cb.gpu = upload.gpu;
    }
    if (assembled_) for (auto& set : sets_) {
        if (!set.equipment || !set.equipment->current) continue;
        if (ext.first_note(0x45515549504D454Eull))
            ext.note_estimate("animation equipment: synchronized clip and wrist-relative weapon placement",
                              "clip name, frame count and rig match; runtime equipment selection and IK are not decoded");
        auto& prop = *set.equipment;
        PlacementConstants cb{};
        std::ranges::copy(prop.constants, cb.values.begin());
        auto write_transform = [&](size_t row, const BoneTransform& transform) {
            for (size_t axis = 0; axis < 3; ++axis) {
                std::array<float, 3> basis{};
                basis[axis] = transform.scale;
                const auto v = rotate(transform.rotation, basis);
                cb.values[row + axis] = {v[0], v[1], v[2], 0};
            }
            cb.values[row + 3] = {transform.translation[0], transform.translation[1], transform.translation[2], 1};
        };
        write_transform(0, *prop.current);
        write_transform(8, prop.previous.value_or(*prop.current));
        for (size_t row = 0; row < 3; ++row)
            for (size_t column = 0; column < 4; ++column)
                set.placements.front()[row * 4 + column] = cb.values[column][row];
        std::copy_n(cb.values.begin(), set.model_parameters.size(), set.model_parameters.begin());
        const auto upload = gpu.dynamic(sizeof(cb));
        std::memcpy(upload.cpu, &cb, sizeof(cb));
        prop.gpu = upload.gpu;
    }
    fill_view_externs(ext, w, h, vm);
    ext.set(ext::Frame, 0x00, material_time_);
    ext.set(ext::Frame, 0x04, material_time_);
    // Map materials (including sky layers) evaluate authored day/night curves from Frame +0x10.
    ext.set(ext::Frame, 0x10, frame_inputs ? frame_inputs->get_f(ext::Frame, 0x10) : material_time_of_day_);
    ext.set(ext::Frame, 0x14, material_delta_);
    ext.set(ext::Frame, 0x1C, material_exposure_);
    ext.set(ext::Frame, 0x28, frame_inputs ? frame_inputs->get_f(ext::Frame, 0x28) : material_emissive_gain_);
    estimate_engine_frame(ext, material_time_, material_delta_);
    if (global_values_.size() == global_base_.size() && !global_values_.empty()) {
        ext.channels = global_values_;
    } else if (ext.channels.size() != global_base_.size() || ext.channels != global_base_) {
        if (!global_base_.empty()) ext.channels = global_base_;
    }
    ext.world_channels = global_overrides_;
    const uint8_t rain_extern = direct_materials_ ? 79 : 80;
    const uint8_t pattern_extern = direct_materials_ ? 96 : 97;
    if (rain_ && rain_->valid) {
        ext.set_texture(rain_extern, 0x00, rain_->mask.Get(), DXGI_FORMAT_R32_FLOAT);
        ext.set(rain_extern, 0x10, rain_->scale);
        ext.set(rain_extern, 0x20, rain_->offset);
        ext.note_estimate("overhead visibility (rain occlusion)",
                          "nim draws the scene's depth from straight above (engine pass not decoded)");
    }
    // A single model has no map around it: no atmosphere, no overhead visibility map.
    for (uint8_t id : {ext::Atmosphere, rain_extern, uint8_t(rain_extern + 1), uint8_t(rain_extern + 2)})
        if (!ext.zero_policy(id)) ext.zero_when_missing(id, "world state from a map (not loaded): zero");
    // Water PS uses a projected texture at extern 99 +8, its world-to-UV
    // matrix at +16 and map-local fields in 68. A standalone preview has
    // neither a reflection pass nor a surrounding level. Keep the authored
    // surface shader, with those contributions disabled and a valid sun mask.
    if (!map_geometry_ && direct_materials_ && render_stage == kStageTransparent && frame_inputs &&
        std::ranges::any_of(transparent_items_, [&](size_t index) {
            return std::ranges::any_of(items_[index].ps_material.heap_writes, [](const auto& w) {
                return w.external && w.kind == TfxHeapKind::Texture &&
                       (w.extern_id == 68 || (w.extern_id == 99 && w.offset == 1));
            });
        })) {
        ext.copy_block_from(ext::ShadowMask, *frame_inputs);
        if (!ext.zero_policy(68)) ext.zero_when_missing(68, "standalone water: no map-local field textures or bounds");
        if (!ext.zero_policy(95)) ext.zero_when_missing(95, "standalone water: map texture at +8 unavailable");
        if (!ext.zero_policy(99)) ext.zero_when_missing(99, "standalone water: no planar reflection target");
        ext.set(99, 0x10, vm.vp_abs);
        ext.note_estimate("standalone water: extern 99 projection", "preview camera, no reflected scene");
    }
    // PatternBlending: an engine-produced pattern texture whose producer is not decoded.
    if (!ext.zero_policy(pattern_extern)) ext.zero_when_missing(pattern_extern, "pattern-blending engine input (producer not decoded): zero");
    if (!frame_inputs)
        ext.set(ext::Deferred, 0x00, float4{0, 1.0f / vm.vp_rel.c[3][2], 0, 0});
    if (dynamic_parts_ && !ext.zero_policy(ext::RigidModel))
        ext.zero_when_missing(ext::RigidModel, "per-object engine value of a placed entity (object lighting / SH) not produced: zero");
    if (dynamic_) {
        // RigidModel (goriath layout): local_to_world, position scale / offset, texcoord0
        // scale-offset, all from the model itself. Beyond 0x70 (dynamic SH / AO, skinning
        // constants) the values belong to the engine's object lighting: reported when read.
        for (uint32_t r = 0; r < 7; ++r) ext.set(ext::RigidModel, r * 16, model_cb_[r]);
        if (!ext.zero_policy(ext::RigidModel))
            ext.zero_when_missing(ext::RigidModel, "per-object engine value (object lighting / SH) not produced: zero");
    }
    auto base = ext.environment();
    const ChannelContext cc{&channel_overrides_, &channels_, &channel_defaults_, &ext};
    auto channels_for = [&](const BufferSet& set) {
        ChannelContext result = cc;
        if (set.dynamic) result.defaults = set.model_channels.get(), result.exfil_device = set.exfil_device;
        if (set.actor_channels) result.defaults = set.actor_channels.get();
        return result;
    };
    material_addresses_.clear();
    // Shared scope bindings are fixed per item: resolved once to slots of scope_defs_, whose
    // constants are produced at most once per frame.
    if (!scopes_resolved_) {
        scope_defs_.clear();
        std::map<std::tuple<uint32_t, ShaderStage, uint32_t, bool>, uint32_t> slots;
        for (auto& it : items_) {
            it.scope_slots.clear();
            it.object_params.clear();
            for (auto [stage, sources, required] : {std::tuple{ShaderStage::Vertex, &it.vs_sources, &it.vs_cbvs},
                                                    std::tuple{ShaderStage::Pixel, &it.ps_sources, &it.ps_cbvs}})
                for (const auto reg : *required) {
                    if (reg == 0 || it.own_regs.contains({stage, reg}) || (it.heap_chunk && stage == ShaderStage::Vertex && reg == 1)) continue;
                    const auto source = sources->cbuffer_scopes.find(reg);
                    if (source == sources->cbuffer_scopes.end())
                        throw std::runtime_error(std::format("{}: no original shared scope b{}", it.technique.str(), reg));
                    const auto scope = std::find_if(it.scopes->begin(), it.scopes->end(), [&](const Scope& value) { return value.tag == source->second; });
                    if (scope == it.scopes->end()) throw std::runtime_error("Original shared scope was not loaded");
                    // A dynamic model's object scopes carry its own constants, per placement.
                    if (it.dynamic && (scope->name == "rigid_model" || scope->name == "skinning")) {
                        it.object_params.push_back(scope_root_parameter(stage, reg));
                        continue;
                    }
                    // This hologram shader multiplies its light directly by Frame[1].x,
                    // bypassing the normal emissive gain. Keep its frame separate from glass.
                    const bool glow = !map_geometry_ && stage == ShaderStage::Pixel && scope->name == "frame" &&
                        it.ps_material.direct && it.ps_material.shader.value == 0x80A6047B;
                    const auto key = std::tuple{source->second.value, stage, reg, glow};
                    auto slot = slots.find(key);
                    if (slot == slots.end()) {
                        slot = slots.emplace(key, uint32_t(scope_defs_.size())).first;
                        scope_defs_.push_back({&*scope, stage, reg, glow});
                    }
                    it.scope_slots.emplace_back(scope_root_parameter(stage, reg), slot->second);
                }
        }
        scopes_resolved_ = true;
    }
    scope_frame_.assign(scope_defs_.size(), 0);
    auto scope_address = [&](uint32_t slot) {
        if (scope_frame_[slot]) return scope_frame_[slot];
        const auto& def = scope_defs_[slot];
        const Scope* scope = def.scope;
        const ShaderStage stage = def.stage;
        const uint32_t reg = def.reg;
        std::vector<float4> constants;
        if (frame_inputs && (scope->name == "player_centered_cascaded_grid" || scope->name == "transparent_advanced") &&
            frame_inputs->has_scope_constants(stage, reg))
            constants = frame_inputs->scope_constants(stage, reg);
        else if (ext.has_scope_constants(stage, reg)) constants = ext.scope_constants(stage, reg);
        else if (scope->name == "frame") {
            const auto& frame = frame_inputs ? frame_inputs->frame_constants() : ext.frame_constants();
            constants.assign(frame.begin(), frame.end());
            if (def.preview_glow) {
                constexpr float preview_grid_gain = 0.18f;
                constants[1][0] *= preview_grid_gain * material_emissive_gain_;
                ext.note_estimate("preview hologram: 0.18 x Frame exposure",
                                  "studio exposure for the translucent grid, original scene adaptation unknown");
            }
        } else {
            const auto& core = scope->stages[size_t(scope_stage(stage))];
            const auto disassembly = disassemble_tfx(core.bytecode);
            const bool writes = disassembly.find("pop_output") != std::string::npos;
            if (!writes && core.heap_writes.empty() && std::all_of(core.cbuffer_init.begin(), core.cbuffer_init.end(), [](const float4& value) { return value == float4{}; })) {
                if (!ext.has_scope_constants(stage, reg))
                    throw std::runtime_error(std::format("Missing engine-produced scope \"{}\" (b{})", scope->name, reg));
                constants = ext.scope_constants(stage, reg);
            }
            else {
                try {
                    constants = evaluate_scope(*scope, scope_stage(stage), ext);
                } catch (const std::exception& ex) {
                    throw std::runtime_error(std::format("scope \"{}\" (b{}): {}", scope->name, reg, ex.what()));
                }
            }
        }
        for (const auto& write : scope->stages[size_t(scope_stage(stage))].heap_writes) {
            if (!write.external) throw std::runtime_error("Authored direct shared scope resource is unresolved");
            const auto offset = uint32_t(write.offset) * 8;
            const auto view = ext.texture(write.extern_id, offset);
            if (!view.resource && !ext.estimate_null_texture(write.extern_id, offset))
                throw std::runtime_error(std::format("Missing direct scope {} extern {} +{:X}", scope->name, write.extern_id, offset));
            const bool uav = write.kind == TfxHeapKind::Uav;
            const auto descriptor = game_resource_index(gpu, view, game_heap_kind(view, write.view_type, uav), uav);
            if (write.reg >= constants.size()) constants.resize(size_t(write.reg) + 1);
            constants[write.reg][0] = std::bit_cast<float>(descriptor);
        }
        const auto upload = gpu.dynamic(constants.size() * sizeof(float4));
        std::memcpy(upload.cpu, constants.data(), constants.size() * sizeof(float4));
        return scope_frame_[slot] = upload.gpu;
    };
    const bool transparent = render_stage == kStageTransparent;
    const bool projected = render_stage == kStageProjectedDecal;
    const auto& candidates = projected ? projected_decal_items_ : transparent ? transparent_items_ :
        render_stage == kStageDistortion ? distortion_items_ : render_stage == kStageDecal ? decal_items_ : opaque_items(shadow);
    if (!material_scratch_) material_scratch_ = std::make_unique<MaterialScratch>();
    // Material constants are evaluated after the walk, on the worker pool when the scene is a map
    // (no per-item extern writes): each live (object, technique, stage) once, into its first
    // item's constants, then uploaded in order. Results do not depend on the evaluation order.
    using MaterialJob = MaterialScratch::Job;
    auto& jobs = material_scratch_->jobs;
    auto& pending = material_scratch_->pending;
    auto& job_users = material_scratch_->job_users;  // (item, vs, job)
    jobs.clear();
    pending.clear();
    job_users.clear();
    // A single entity preview writes per-model externs and replaces the evaluated address per
    // placement: evaluated in place, in order, on this thread. A map's items are walked on the
    // worker pool in fixed chunks whose results are merged in item order.
    const bool deferred_evaluation = !assembled_ && !dynamic_ && !projected;
    using Chunk = MaterialScratch::Chunk;  // requests: (item, vs, key, origin)
    auto& chunks = material_scratch_->chunks;
    // Shared tables are claimed by the first item that reaches them in this call.
    auto& stamps = material_scratch_->table_stamps;
    {
        size_t need = 0;
        for (const auto index : candidates)
            need = std::max<size_t>(need, items_[index].srv_first + size_t(items_[index].srv_copies) * kItemSrvs);
        if (stamps.size() < need) {
            stamps = std::vector<std::atomic<uint32_t>>(need + need / 2);
            material_scratch_->epoch = 0;
        }
    }
    const uint32_t epoch = ++material_scratch_->epoch;
    // Shared scopes are produced at most once per call, by whichever item needs them first.
    std::mutex scope_mutex;
    auto& scope_ready = material_scratch_->scope_ready;
    if (scope_ready.size() != scope_defs_.size()) scope_ready = std::vector<std::atomic<uint64_t>>(scope_defs_.size());
    else for (auto& slot : scope_ready) slot.store(0, std::memory_order_relaxed);
    auto shared_scope = [&](uint32_t slot) -> D3D12_GPU_VIRTUAL_ADDRESS {
        if (const auto a = scope_ready[slot].load(std::memory_order_acquire)) return a;
        std::lock_guard lock(scope_mutex);
        if (const auto a = scope_ready[slot].load(std::memory_order_relaxed)) return a;
        const auto a = scope_address(slot);
        scope_ready[slot].store(a, std::memory_order_release);
        return a;
    };
    auto bind_atlases = [&](TfxEnvironment& env, const Item& item) {
        if (item.ps_atlases.empty()) return;
        const auto atlases = std::span(item.ps_atlases);
        env.texture_layer_count = [atlases](uint8_t operand) {
            for (const auto& atlas : atlases)
                if (operand == atlas.operands.scale || (atlas.operands.step != AtlasOperands::kUnspecified && operand == atlas.operands.step))
                    return atlas.uv;
            throw std::runtime_error("TFX: texture atlas UV operand is unresolved");
        };
        env.atlas_frame_count = [atlases](uint8_t operand, uint8_t) {
            for (const auto& atlas : atlases)
                if (atlas.operands.count != AtlasOperands::kUnspecified && operand == atlas.operands.count) return float(atlas.frames);
            throw std::runtime_error("TFX: texture atlas frame count operand is unresolved");
        };
        ext.note_estimate("animated texture atlas: TFX 0x68 UVs and 0x69 frame count",
                          "operand pairs and shader sampling match atlas metadata and successive frames in the game texture");
    };
    auto material_env = [&](const Item& it, const ChannelContext& channels, bool vs) {
        auto env = with_channels(base, channels, vs);
        if (it.preview_sky_weights[0]) {
            env.global_channel = [source = std::move(env.global_channel), weights = it.preview_sky_weights](uint8_t index) {
                auto value = source(index);
                if (index && (index == weights[0] || index == weights[1])) value[0] = 1;
                return value;
            };
        }
        if (!vs) bind_atlases(env, it);
        return env;
    };
    auto bind_heap_writes = [&](const Item& it, const TechniqueStage& material, std::vector<float4>& cb, bool vs) {
        for (const auto& write : material.heap_writes) {
            uint32_t descriptor;
            if (write.kind == TfxHeapKind::Sampler) descriptor = (vs ? it.vs_heap_samplers : it.ps_heap_samplers).at(write.reg);
            else if (!write.external) descriptor = (vs ? it.vs_heap_views : it.ps_heap_views).at(write.reg);
            else {
                const auto view = ext.texture(write.extern_id, uint32_t(write.offset) * 8);
                if (!view.resource && !ext.estimate_null_texture(write.extern_id, uint32_t(write.offset) * 8))
                    throw std::runtime_error(std::format("Missing direct material extern {} +{:X}", write.extern_id, write.offset * 8));
                const bool uav = write.kind == TfxHeapKind::Uav;
                descriptor = game_resource_index(gpu, view, game_heap_kind(view, write.view_type, uav), uav);
            }
            if (write.reg >= cb.size()) cb.resize(size_t(write.reg) + 1);
            cb[write.reg][0] = std::bit_cast<float>(descriptor);
        }
    };
    // The object's position is per placement: one set of constants for each (on this thread).
    auto placement_constants = [&](size_t index, const ChannelContext& model_cc) {
        auto& it = items_[index];
        const auto& set = sets_[it.buffers];
        it.vs_placement_addresses.clear();
        it.ps_placement_addresses.clear();
        if (!it.vs_reads_position && !it.ps_reads_position) return;
        auto at = [&](const TechniqueStage& material, std::vector<float4>& cb, float4 position, bool vs) {
            ChannelContext pc = model_cc;
            pc.world_position = &position;
            evaluate_tfx(material.bytecode, material.constants, material.cbuffer_init, cb, material_env(it, pc, vs), false);
            bind_heap_writes(it, material, cb, vs);
            const auto a = gpu.dynamic(cb.size() * sizeof(float4));
            std::memcpy(a.cpu, cb.data(), cb.size() * sizeof(float4));
            return a.gpu;
        };
        if (set.dynamic) {
            if (it.vs_reads_position) it.vs_placement_addresses.resize(set.placements.size());
            if (it.ps_reads_position) it.ps_placement_addresses.resize(set.placements.size());
            auto placement = [&](uint32_t i) {
                const auto& p = set.placements[i];
                const float4 position{p[3], p[7], p[11], 1};
                if (it.vs_reads_position) it.vs_placement_addresses[i] = at(it.vs_material, it.vs_constants, position, true);
                if (it.ps_reads_position) it.ps_placement_addresses[i] = at(it.ps_material, it.ps_constants, position, false);
            };
            if (set.cull == UINT32_MAX)
                for (uint32_t i = 0; i < std::min<size_t>(set.placements.size(), set.instances); ++i) placement(i);
            else
                for (const auto i : cull_groups_[set.cull].views[visibility_pass_].visible_placements) placement(i);
        } else if (dynamic_) {
            const float4 position{model_cb_[3][0], model_cb_[3][1], model_cb_[3][2], 1};
            if (it.vs_reads_position) it.vs_address = at(it.vs_material, it.vs_constants, position, true);
            if (it.ps_reads_position) it.ps_address = at(it.ps_material, it.ps_constants, position, false);
        }
    };
    auto process = [&](size_t index, Chunk& chunk) {
        auto& it = items_[index];
        if (shadow && !it.shadow_pso) return;
        if (it.light_grid) it.light_grid_ready = frame_inputs && frame_inputs->texture(ext::Transparent, 0x28).resource;
        if (!item_instances(it)) return;  // culled this frame: not drawn, nothing to evaluate
      try {
        const auto& set = sets_[it.buffers];
        if (it.decal_volume)
            ext.set(0x2D, 0x20, float4{it.decal_volume->half_thickness, 0, 0, 0});
        if (assembled_) {
            for (uint32_t row = 0; row < set.model_parameters.size(); ++row)
                ext.set(ext::RigidModel, row * 16, set.model_parameters[row]);
        }
        it.scope_addresses.resize(it.scope_slots.size());
        for (size_t k = 0; k < it.scope_slots.size(); ++k)
            it.scope_addresses[k] = {it.scope_slots[k].first, shared_scope(it.scope_slots[k].second)};
        auto evaluate = [&](const TechniqueStage& material, std::vector<float4>& cb, const GpuBuffer& fixed, bool vs) {
            if (!(vs ? it.vs_live : it.ps_live) && material.heap_writes.empty()) return fixed.gpu;
            const bool model_inputs = assembled_ || (set.model_channels && !set.model_channels->empty());
            // An actor with its own object state evaluates apart from the other copies of its model.
            const uint64_t object = projected ? (uint64_t(1) << 29) | index
                                    : set.actor_channels ? (uint64_t(1) << 30) | it.buffers
                                    : model_inputs ? uint64_t(set.model.value - TagHash::kBase) + 1 : 0;
            const uint64_t key = (object << 33) | (uint64_t(it.technique.value) << 1) | uint64_t(vs);
            if (deferred_evaluation) {
                const bool origin = (vs ? it.vs_reads_position : it.ps_reads_position) > 0 && (dynamic_ || set.dynamic);
                chunk.requests.emplace_back(index, vs, key, origin);
                return D3D12_GPU_VIRTUAL_ADDRESS(0);
            }
            if (auto shared = material_addresses_.find(key); shared != material_addresses_.end()) return shared->second;
            // A placed object's position is filled in per placement below: not reported as unset here.
            static const float4 origin{0, 0, 0, 1};
            ChannelContext ec = channels_for(set);
            if ((vs ? it.vs_reads_position : it.ps_reads_position) > 0 && (dynamic_ || set.dynamic)) ec.world_position = &origin;
            evaluate_tfx(material.bytecode, material.constants, material.cbuffer_init, cb, material_env(it, ec, vs), false);
            bind_heap_writes(it, material, cb, vs);
            const auto a = gpu.dynamic(cb.size() * sizeof(float4));
            std::memcpy(a.cpu, cb.data(), cb.size() * sizeof(float4));
            material_addresses_.emplace(key, a.gpu);
            return a.gpu;
        };
        // Static parts with the same views share one descriptor table (add_mesh_parts): its
        // engine views are written once per call. A failure to resolve them fails every sharer
        // (applied after the walk).
        const uint32_t table = it.srv_first + (srv_frame_ % it.srv_copies) * kItemSrvs;
        const bool shared_table = stamps[table].exchange(epoch, std::memory_order_relaxed) == epoch;
        auto bind_shared = [&](const StageResourceSources& sources, const auto& kinds, bool vs) {
            if (shared_table) return;
            for (const auto& [slot, source] : sources.extern_textures) {
                const auto kind = kinds.find(slot);
                if (kind == kinds.end()) continue;
                const auto view = ext.texture(source.extern_id, uint32_t(source.offset) * 8);
                const uint32_t table_slot = (vs ? kPsSrvs : 0) + slot;
                if (it.srv_copies == 1) {
                    Item::WrittenView now{view.resource, view.resource ? nullptr : static_cast<const void*>(&it), uint32_t(view.format),
                                          view.stride, view.elements, view.mip, view.first_element};
                    auto& last = it.written[table_slot];
                    if (last == now) continue;  // unchanged since it was written (and reported)
                    last = now;
                }
                if (!view.resource && ext.estimate_null_texture(source.extern_id, uint32_t(source.offset) * 8)) {
                    create_texture_srv(gpu.device(), nullptr, kind->second,
                        gpu.srv().cpu(it.srv_first + (srv_frame_ % it.srv_copies) * kItemSrvs + (vs ? kPsSrvs : 0) + slot));
                    continue;
                }
                if (!view.resource) throw std::runtime_error(std::format("{}: missing game {} t{} from extern {} byte 0x{:X}",
                    it.technique.str(), vs ? "VS" : "PS", slot, source.extern_id, uint32_t(source.offset) * 8));
                write_game_srv(gpu.device(), view, kind->second,
                    gpu.srv().cpu(it.srv_first + (srv_frame_ % it.srv_copies) * kItemSrvs + (vs ? kPsSrvs : 0) + slot));
            }
        };
        try {
            bind_shared(it.vs_sources, it.vs_kinds, true);
            if (!shadow) bind_shared(it.ps_sources, it.ps_kinds, false);
        } catch (const std::exception& ex) {
            chunk.table_errors.emplace_back(table, ex.what());
            throw;
        }
        if (it.vs_reads_position < 0) it.vs_reads_position = reads_object_position(it.vs_material);
        if (it.ps_reads_position < 0) it.ps_reads_position = reads_object_position(it.ps_material);
        it.vs_address = evaluate(it.vs_material, it.vs_constants, it.vs_cb0, true);
        // Shadow pipelines keep the pixel shader (alpha-tested parts clip), so its constants are
        // this frame's too: the last colour pass's address is in the upload ring's other half,
        // which the next frame rewrites while this one may still run (page fault, 3.135).
        it.ps_address = evaluate(it.ps_material, it.ps_constants, it.cb0, false);
        if (deferred_evaluation) {
            it.vs_placement_addresses.clear();
            it.ps_placement_addresses.clear();
            if (it.vs_reads_position || it.ps_reads_position) chunk.placements.push_back(index);
        } else {
            placement_constants(index, channels_for(set));
        }
      } catch (const std::exception& ex) {
        // One part without its game inputs is left out (never drawn with invented values);
        // the rest of the scene still draws.
        it.failed = true;
        chunk.notes.push_back(std::format("{}: not drawn: {}", it.technique.str(), ex.what()));
      }
    };
    constexpr size_t kChunk = 256;
    const size_t chunk_count = deferred_evaluation ? (candidates.size() + kChunk - 1) / kChunk : 1;
    if (chunks.size() < chunk_count) chunks.resize(chunk_count);
    for (size_t c = 0; c < chunk_count; ++c) {
        auto& chunk = chunks[c];
        chunk.notes.clear();
        chunk.requests.clear();
        chunk.placements.clear();
        chunk.table_errors.clear();
    }
    if (deferred_evaluation) {
        WorkerPool::instance().parallel_for(chunk_count, [&](size_t c) {
            const size_t end = std::min(candidates.size(), (c + 1) * kChunk);
            for (size_t i = c * kChunk; i < end; ++i) process(candidates[i], chunks[c]);
        });
    } else {
        for (const auto index : candidates) process(index, chunks[0]);
    }
    // Merge in item order.
    std::unordered_map<uint32_t, std::string> failed_tables;
    for (size_t c = 0; c < chunk_count; ++c) {
        auto& chunk = chunks[c];
        for (auto& n : chunk.notes) notes_.push_back(std::move(n));
        for (auto& [table, error] : chunk.table_errors) failed_tables.try_emplace(table, std::move(error));
        for (const auto& [index, vs, key, origin] : chunk.requests) {
            const auto [job, added] = pending.find_or_insert(key, jobs.size());
            if (added) jobs.push_back(MaterialJob{index, vs, channels_for(sets_[items_[index].buffers]), {0, 0, 0, 1}, origin, {}});
            job_users.emplace_back(index, vs, job);
        }
    }
    if (!failed_tables.empty())
        for (const auto index : candidates) {
            auto& it = items_[index];
            if (it.failed || !item_instances(it)) continue;
            const auto f = failed_tables.find(it.srv_first + (srv_frame_ % it.srv_copies) * kItemSrvs);
            if (f == failed_tables.end()) continue;
            it.failed = true;
            notes_.push_back(std::format("{}: not drawn: {}", it.technique.str(), f->second));
        }
    for (size_t c = 0; c < chunk_count; ++c)
        for (const auto index : chunks[c].placements) {
            auto& it = items_[index];
            if (it.failed) continue;
            try {
                placement_constants(index, channels_for(sets_[it.buffers]));
            } catch (const std::exception& ex) {
                it.failed = true;
                notes_.push_back(std::format("{}: not drawn: {}", it.technique.str(), ex.what()));
            }
        }
    if (jobs.empty()) return;
    auto run_job = [&](size_t j) {
        auto& job = jobs[j];
        auto& it = items_[job.item];
        try {
            ChannelContext ec = job.channels;
            if (job.origin) ec.world_position = &job.origin_storage;
            auto env = material_env(it, ec, job.vs);
            const auto& material = job.vs ? it.vs_material : it.ps_material;
            evaluate_tfx(material.bytecode, material.constants, material.cbuffer_init, job.vs ? it.vs_constants : it.ps_constants, env, false);
        } catch (const std::exception& ex) {
            job.error = ex.what();
        }
    };
    WorkerPool::instance().parallel_for(jobs.size(), run_job, 8);
    auto& job_addresses = material_scratch_->job_addresses;
    job_addresses.assign(jobs.size(), 0);
    for (size_t j = 0; j < jobs.size(); ++j) {
        auto& job = jobs[j];
        if (!job.error.empty()) continue;
        auto& it = items_[job.item];
        auto& cb = job.vs ? it.vs_constants : it.ps_constants;
        try {
            bind_heap_writes(it, job.vs ? it.vs_material : it.ps_material, cb, job.vs);
            const auto upload = gpu.dynamic(cb.size() * sizeof(float4));
            std::memcpy(upload.cpu, cb.data(), cb.size() * sizeof(float4));
            job_addresses[j] = upload.gpu;
        } catch (const std::exception& ex) {
            job.error = ex.what();
        }
    }
    for (const auto& [index, vs, j] : job_users) {
        auto& it = items_[index];
        if (it.failed) continue;
        if (!jobs[j].error.empty()) {
            it.failed = true;
            notes_.push_back(std::format("{}: not drawn: {}", it.technique.str(), jobs[j].error));
            continue;
        }
        (vs ? it.vs_address : it.ps_address) = job_addresses[j];
    }
}

void StaticMeshScene::draw_items(Gpu& gpu, ID3D12GraphicsCommandList* cl, uint8_t stage, uint32_t w, uint32_t h, const ViewMatrices& vm,
                                 bool shadow, const GameLighting* lighting) {
    srv_frame_ = frame_table_copy(gpu);
    const D3D12_VIEWPORT vp{0, 0, float(w), float(h), 0, 1};
    const D3D12_RECT sc{0, 0, LONG(w), LONG(h)};
    ID3D12DescriptorHeap* heaps[] = {gpu.srv().heap(), gpu.sampler_heap()};
    resolve_pipelines();
    cl->RSSetViewports(1, &vp);
    cl->RSSetScissorRects(1, &sc);
    cl->SetDescriptorHeaps(UINT(std::size(heaps)), heaps);
    struct ReflectionBinding {
        uint32_t srv;
        D3D12_GPU_VIRTUAL_ADDRESS constants;
    };
    struct DrawState {
        uint32_t buffers = UINT32_MAX, table = UINT32_MAX;
        uint32_t reflection = UINT32_MAX;
        ID3D12RootSignature* root = nullptr;
        ID3D12PipelineState* pso = nullptr;
        D3D_PRIMITIVE_TOPOLOGY topology = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
        std::array<D3D12_GPU_VIRTUAL_ADDRESS, 31> cbv{};
    };
    auto draw = [&](ID3D12GraphicsCommandList* commands, DrawState& state, const Item& it, uint32_t instances,
                    uint32_t first_instance, const ReflectionBinding* reflection = nullptr) {
        if (!(shadow ? it.shadow_pso : it.pso)) return;  // its pipeline failed to compile
        const bool root_changed = state.root != it.root_sig.Get();
        if (root_changed) {
            commands->SetGraphicsRootSignature(state.root = it.root_sig.Get());
            state.cbv = {};
            state.table = UINT32_MAX;
            state.reflection = UINT32_MAX;
        }
        const auto& set = sets_[it.buffers];
        if (it.buffers != state.buffers) {
            state.buffers = it.buffers;
            commands->IASetIndexBuffer(it.decal_volume ? nullptr : &set.ibv);
            commands->IASetVertexBuffers(0, 4, set.vbv);
        }
        if (!it.dynamic && !it.decal_volume && (root_changed || state.cbv[2] != set.t2.gpu)) {
            commands->SetGraphicsRootShaderResourceView(2, set.t2.gpu);
            state.cbv[2] = set.t2.gpu;
        }
        ID3D12PipelineState* pso = shadow ? it.shadow_pso.Get() : it.pso.Get();
        if (state.pso != pso) commands->SetPipelineState(state.pso = pso);
        auto set_cbv = [&](uint32_t param, D3D12_GPU_VIRTUAL_ADDRESS address) {
            if (state.cbv[param] == address) return;
            state.cbv[param] = address;
            commands->SetGraphicsRootConstantBufferView(param, address);
        };
        set_cbv(0, it.ps_address);
        set_cbv(6, it.vs_address);
        const uint32_t advanced = scope_root_parameter(ShaderStage::Pixel, 8);
        for (const auto& [param, address] : it.scope_addresses)
            set_cbv(param, reflection && param == advanced ? reflection->constants : address);
        for (const auto& [param, buffer] : it.own_cbvs) set_cbv(param, buffer.gpu);
        if (it.heap_chunk) set_cbv(scope_root_parameter(ShaderStage::Vertex, 1), set.heap_model_cb.gpu);
        const uint32_t first = it.srv_first + (srv_frame_ % it.srv_copies) * kItemSrvs;
        if (state.table != first) {
            state.table = first;
            commands->SetGraphicsRootDescriptorTable(3, gpu.srv().gpu(first));
            commands->SetGraphicsRootDescriptorTable(it.dynamic ? 2 : 30, gpu.srv().gpu(first + kPsSrvs));
        }
        if (reflection && state.reflection != reflection->srv) {
            state.reflection = reflection->srv;
            commands->SetGraphicsRootDescriptorTable(it.dynamic ? 30 : 31, gpu.srv().gpu(reflection->srv));
        }
        const auto topology = it.part.primitive_type == 5 ? D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP : D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
        if (state.topology != topology) commands->IASetPrimitiveTopology(state.topology = topology);
        if (it.decal_volume) {
            commands->DrawInstanced(kDecalBoxVertices, it.decal_volume->count, 0, it.decal_volume->first);
        } else if (it.dynamic) {
            for (size_t p = first_instance; p < size_t(first_instance) + instances; ++p) {
                const auto object = set.equipment ? set.equipment->gpu : set.object_cb.gpu + p * sizeof(PlacementConstants);
                for (uint32_t param : it.object_params) set_cbv(param, object);
                if (p < it.ps_placement_addresses.size()) set_cbv(0, it.ps_placement_addresses[p]);
                if (p < it.vs_placement_addresses.size()) set_cbv(6, it.vs_placement_addresses[p]);
                commands->DrawIndexedInstanced(it.part.index_count, it.preview_instances, it.part.index_start, 0, 0);
            }
        } else commands->DrawIndexedInstanced(it.part.index_count, instances, it.part.index_start, 0, first_instance);
    };
    if (stage == kStageTransparent) {
        auto& ordered = transparent_draw_scratch_;
        ordered.clear();
        auto enqueue = [&](const Item& item, uint32_t instance, float depth, V3 centre, bool sky = false) {
            ordered.push_back({&item, instance, std::isfinite(depth) ? depth : 0, centre, sky});
        };
        for (const auto index : transparent_items_) {
            const auto& it = items_[index];
            if (!item_instances(it)) continue;
            const auto& set = sets_[it.buffers];
            if (it.dynamic || set.cull == UINT32_MAX) {
                if (set.actor >= 0 && !actors_[size_t(set.actor)].rows) continue;
                if (set.actor >= 0 && size_t(set.actor) < actor_in_view_.size() && actor_in_view_[size_t(set.actor)] != 1) continue;
                const auto c = set.model_center;
                auto placement = [&](uint32_t i) {
                    if (!set.sky_order.empty()) {
                        enqueue(it, i, set.sky_order[i], {}, true);
                        return;
                    }
                    if (set.equipment) {
                        const auto p = transform_point(*set.equipment->current, {c.x, c.y, c.z});
                        const V3 pos{p[0], p[1], p[2]};
                        enqueue(it, i, dot(pos - vm.eye, vm.fwd), pos);
                        return;
                    }
                    const auto& p = set.actor >= 0
                        ? *actors_[size_t(set.actor)].rows : set.placements[i];
                    const V3 pos{p[0] * c.x + p[1] * c.y + p[2] * c.z + p[3],
                                 p[4] * c.x + p[5] * c.y + p[6] * c.z + p[7],
                                 p[8] * c.x + p[9] * c.y + p[10] * c.z + p[11]};
                    enqueue(it, i, dot(pos - vm.eye, vm.fwd), pos);
                };
                if (set.cull == UINT32_MAX)
                    for (uint32_t i = 0; i < set.placements.size(); ++i) placement(i);
                else
                    for (const auto i : cull_groups_[set.cull].views[visibility_pass_].visible_placements) placement(i);
            } else {
                const auto& group = cull_groups_[set.cull];
                const auto& view = group.views[visibility_pass_];
                for (uint32_t lods = it.lod_mask & view.visible_lods; lods; lods &= lods - 1) {
                    const auto l = std::countr_zero(lods);
                    for (uint32_t i = view.first[l]; i < view.first[l] + view.count[l]; ++i) {
                        const auto& sphere = group.spheres[view.visible_indices[i]];
                        enqueue(it, i, view.visible_depths[i], {sphere[0], sphere[1], sphere[2]});
                    }
                }
            }
        }
        // Preserve the authored part order for equal depths, including parts of one placement.
        std::stable_sort(ordered.begin(), ordered.end(), [](const TransparentDraw& a, const TransparentDraw& b) {
            if (a.sky != b.sky) return a.sky;
            // Sky records hold an ascending layer order at +0x64 (stars/dome -110..-90 first,
            // distant planets/clouds/horizon layers in ascending order); world transparents draw
            // back to front by camera view depth.
            return a.sky ? a.depth < b.depth : a.depth > b.depth;
        });
        world_transparent_draws_ = 0;
        sky_transparent_draws_ = 0;
        transparent_local_reflections_ = transparent_sky_reflections_ = transparent_local_probes_ = 0;
        if (lighting && lighting->cubemap_generation() != transparent_probe_gen_) {
            transparent_probe_cache_.clear();
            transparent_probe_gen_ = lighting->cubemap_generation();
        }
        std::map<TransparentProbes, ReflectionBinding> reflection_bindings;
        DrawState state;
        for (const auto& entry : ordered) {
            const auto& it = *entry.item;
            const ReflectionBinding* binding = nullptr;
            if (it.object_reflection) {
                TransparentProbes probes;
                if (!entry.sky) {
                    const auto& set = sets_[it.buffers];
                    if (set.actor >= 0 || set.equipment || (!it.dynamic && set.cull == UINT32_MAX)) {
                        probes = lighting->transparent_probes_at(entry.centre);
                    } else {
                        const uint32_t group = it.dynamic ? it.buffers : set.cull;
                        // Packed visible indices change with culling and LOD. Use the stable placement ID.
                        const uint32_t placement = it.dynamic ? entry.instance : cull_groups_[group].views[visibility_pass_].visible_indices[entry.instance];
                        const uint64_t key = (uint64_t(it.dynamic) << 63) | (uint64_t(group) << 32) | placement;
                        const auto [slot, first] = transparent_probe_cache_.try_emplace(key);
                        if (first) slot->second = lighting->transparent_probes_at(entry.centre);
                        probes = slot->second;
                    }
                }
                const auto [slot, first] = reflection_bindings.try_emplace(probes);
                if (first) {
                    const auto reflection = lighting->transparent_reflection(probes);
                    const uint32_t srv = gpu.transient_descriptors(2);
                    create_texture_srv(gpu.device(), reflection.cube, BindingKind::TextureCube, gpu.srv().cpu(srv));
                    create_texture_srv(gpu.device(), reflection.secondary, BindingKind::TextureCube, gpu.srv().cpu(srv + 1));
                    const auto upload = gpu.dynamic(sizeof(reflection.constants));
                    std::memcpy(upload.cpu, reflection.constants.data(), sizeof(reflection.constants));
                    slot->second = {srv, upload.gpu};
                }
                binding = &slot->second;
                if (probes.primary) ++transparent_local_reflections_;
                else ++transparent_sky_reflections_;
            }
            draw(cl, state, it, 1, entry.instance, binding);
            if (entry.sky) ++sky_transparent_draws_;
            else ++world_transparent_draws_;
        }
        std::set<size_t> local_probes;
        for (const auto& [probes, binding] : reflection_bindings) {
            if (probes.primary) local_probes.insert(probes.primary);
            if (probes.secondary) local_probes.insert(probes.secondary);
        }
        transparent_local_probes_ = local_probes.size();
        return;
    }
    auto record = [&](ID3D12GraphicsCommandList* commands, std::span<const size_t> items, bool blended) {
        DrawState state;
        for (const auto index : items) {
            const auto& it = items_[index];
            if (it.blended != blended || (shadow && !it.shadow_pso)) continue;
            const uint32_t instances = item_instances(it);
            if (!instances) continue;
            const auto& set = sets_[it.buffers];
            if (!shadow && set.actor >= 0 && size_t(set.actor) < actor_in_view_.size() && actor_in_view_[size_t(set.actor)] != 1) continue;
            if (set.cull == UINT32_MAX) draw(commands, state, it, instances, 0);
            else if (it.dynamic) {
                for (const auto i : cull_groups_[set.cull].views[visibility_pass_].visible_placements) draw(commands, state, it, 1, i);
            } else {
                const auto& group = cull_groups_[set.cull].views[visibility_pass_];
                for (uint32_t lods = it.lod_mask & group.visible_lods; lods; lods &= lods - 1) {
                    const auto level = std::countr_zero(lods);
                    draw(commands, state, it, group.count[level], group.first[level]);
                }
            }
        }
    };
    if (stage == kStageDistortion) {
        record(cl, distortion_items_, false);
        return;
    }
    if (stage == kStageProjectedDecal) {
        DrawState state;
        for (const size_t index : projected_decal_items_) {
            const auto& item = items_[index];
            if (const auto instances = item_instances(item); instances)
                draw(cl, state, item, instances, item.decal_volume->first);
        }
        return;
    }
    const std::span<const size_t> opaque(stage == kStageDecal ? decal_items_ : opaque_items(shadow));
    std::array<DrawBundle*, kDrawBundles> bundles{};
    size_t available = 0;
    if (opaque.size() >= 1800 && bundles_allowed_) {
        // Not by pending_fence(): a flush() of the immediate list during this frame signals past
        // it while the frame list holding the bundle is still open (DEVICE_HUNG, page fault in
        // ExecuteBundle). A bundle is reset only once the frame that executed it completed.
        for (auto& bundle : draw_bundles_) {
            if (bundle.epoch != UINT64_MAX && !gpu.epoch_done(bundle.epoch)) continue;
            bundles[available++] = &bundle;
            if (available == bundles.size()) break;
        }
    }
    if (available == bundles.size()) {
        const size_t chunk = opaque.size() / bundles.size();
        for (auto* bundle : bundles) {
            if (!bundle->allocator) {
                check_hr(gpu.device()->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_BUNDLE, IID_PPV_ARGS(&bundle->allocator)), "draw bundle allocator");
                check_hr(gpu.device()->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_BUNDLE, bundle->allocator.Get(), nullptr,
                                                        IID_PPV_ARGS(&bundle->list)), "draw bundle");
                check_hr(bundle->list->Close(), "new draw bundle");
            }
            check_hr(bundle->allocator->Reset(), "reset draw bundle allocator");
            check_hr(bundle->list->Reset(bundle->allocator.Get(), nullptr), "reset draw bundle");
        }
        std::array<const char*, kDrawBundles> bundle_errors{};
        auto fill_bundle = [&](size_t i) {
            auto* commands = bundles[i]->list.Get();
            commands->SetDescriptorHeaps(UINT(std::size(heaps)), heaps);
            record(commands, opaque.subspan(i * chunk, i + 1 == bundles.size() ? opaque.size() - i * chunk : chunk), false);
            bundle_errors[i] = FAILED(commands->Close()) ? "close draw bundle" : nullptr;
        };
        WorkerPool::instance().parallel_for(bundles.size(), fill_bundle, 1);
        for (const char* error : bundle_errors)
            if (error) throw std::runtime_error(error);
        for (auto* bundle : bundles) {
            cl->ExecuteBundle(bundle->list.Get());
            bundle->epoch = gpu.epoch();
        }
    } else {
        record(cl, opaque, false);
    }
    // Blended G-buffer items (decals) go over opaque surfaces.
    if (!shadow) {
        if (stage == kStageDecal) record(cl, opaque, true);
        else if (!visibility_[visibility_pass_].blended.empty()) record(cl, visibility_[visibility_pass_].blended, true);
    }
}

void StaticMeshScene::load_animation_equipment(Gpu& gpu, const std::vector<std::vector<InputElement>>& layouts,
                                               std::span<const ModelSkinPose> poses) {
    if (pending_equipment_.empty()) return;
    for (const auto& pose : poses) {
        if (!pose.placement) continue;
        const auto part = std::ranges::find(pending_equipment_, pose.model, &PreparedMesh::tag);
        if (part == pending_equipment_.end()) continue;
        const std::array<float, 12> identity{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
        auto prepared = std::move(*part);
        pending_equipment_.erase(part);
        add_mesh(gpu, std::move(prepared), layouts, std::span(&identity, 1));
        gpu.flush();
    }
}

void StaticMeshScene::set_skin_poses(std::vector<ModelSkinPose> poses) {
    for (auto& set : sets_) {
        if (!set.equipment && !set.preview_skin_cb) continue;
        const auto pose = std::ranges::find(poses, set.model, &ModelSkinPose::model);
        if (set.skin_src || set.skin_upload[0]) {
            const auto c = set.skin_pack_offset, s = set.skin_scale;
            const auto bones = pose == poses.end() ? std::span<const BoneTransform>{} : std::span<const BoneTransform>(pose->bones);
            set.skin_range = preview_skin_range({c.x,c.y,c.z}, {s.x,s.y,s.z}, bones);
            // t2 and t4 both read this frame's packed positions.
            for (size_t row : {12u, 13u}) {
                if (set.preview_skin_cb) set.preview_skin_cb->values[row][3] = set.skin_range;
                if (set.equipment) set.equipment->constants[row][3] = set.skin_range;
            }
        }
        if (!set.equipment) continue;
        auto& prop = *set.equipment;
        prop.previous = prop.current;
        prop.current = pose == poses.end() ? std::nullopt : pose->placement;
    }
    skin_poses_ = std::move(poses);
    skin_dirty_ = skinned_;
    ++shadow_generation_;
}

// Linear blend skinning of every skinned buffer set, packed into this frame's upload buffer and
// copied into the streams the vertex shaders read. Runs at most once per frame (from
// render_gbuffer), so alternating between the kFramesInFlight upload buffers is safe. Sets are
// skinned in parallel (many actors in a map); the copies are recorded afterwards in order.
// The game poses skinned vertices in a compute pass; this one writes the same packed streams
// (21/21/22-bit snorm position, octahedral normal and tangent) that pack_skin_vertex does on the CPU.
static constexpr const char* kSkinHlsl = R"(
struct Vertex { float3 p; float3 n; float3 t; uint2 bones; float4 weights; };
StructuredBuffer<Vertex> src : register(t0);
StructuredBuffer<float4> mats : register(t1);
RWByteAddressBuffer pos_out : register(u0);
RWByteAddressBuffer nrm_out : register(u1);
cbuffer C : register(b0) { uint count; uint bone_count; float inv_range; uint posed; float3 pack_offset; uint pad; };
int quant(float v, int bits) {
    const int d = 1 << (bits - 1);
    const float s = clamp(v, -1.0, 0.999999) * float(d);
    return clamp(int(sign(s) * floor(abs(s) + 0.5)), -d, d - 1);
}
float2 oct(float3 v) {
    const float sum = abs(v.x) + abs(v.y) + abs(v.z);
    if (sum <= 1e-12) return float2(0, 0);
    float x = v.x / sum, y = v.y / sum;
    if (v.z / sum < 0) {
        const float ox = x;
        x = (1 - abs(y)) * (x >= 0 ? 1.0 : -1.0);
        y = (1 - abs(ox)) * (y >= 0 ? 1.0 : -1.0);
    }
    return float2(x, y);
}
[numthreads(64, 1, 1)] void main(uint i : SV_DispatchThreadID) {
    if (i >= count) return;
    const Vertex v = src[i];
    float3 p = v.p, n = v.n, t = v.t;
    if (posed) {
        float4 r0 = 0, r1 = 0, r2 = 0;
        float total = 0;
        [unroll] for (uint k = 0; k < 4; ++k) {
            const float w = v.weights[k];
            const uint b = ((k < 2 ? v.bones.x : v.bones.y) >> ((k & 1) * 16)) & 0xFFFF;
            if (w <= 0 || b >= bone_count) continue;
            r0 += mats[b * 3] * w;
            r1 += mats[b * 3 + 1] * w;
            r2 += mats[b * 3 + 2] * w;
            total += w;
        }
        if (total > 0) {
            p = float3(dot(r0.xyz, p) + r0.w, dot(r1.xyz, p) + r1.w, dot(r2.xyz, p) + r2.w);
            n = float3(dot(r0.xyz, n), dot(r1.xyz, n), dot(r2.xyz, n));
            t = float3(dot(r0.xyz, t), dot(r1.xyz, t), dot(r2.xyz, t));
        }
    }
    p = (p - pack_offset) * inv_range;
    const uint x = asuint(quant(p.x, 21)), y = asuint(quant(p.y, 21)), z = asuint(quant(p.z, 22));
    pos_out.Store2(i * 8, uint2((x & 0x1FFFFF) | ((y & 0x7FF) << 21), ((y >> 11) & 0x3FF) | ((z & 0x3FFFFF) << 10)));
    const float2 on = oct(n), ot = oct(t);
    nrm_out.Store2(i * 8, uint2((asuint(quant(on.y, 16)) << 16) | (asuint(quant(on.x, 16)) & 0xFFFF),
                                (asuint(quant(ot.y, 16)) << 16) | (asuint(quant(ot.x, 16)) & 0xFFFF)));
}
)";

bool StaticMeshScene::ensure_skin_pipeline(Gpu& gpu) {
    if (skin_pso_) return true;
    if (skin_pipeline_failed_ || std::getenv("NIM_CPU_SKIN")) return false;
    try {
        ComPtr<ID3DBlob> code, err;
        if (FAILED(D3DCompile(kSkinHlsl, std::strlen(kSkinHlsl), "nim_skin.hlsl", nullptr, nullptr, "main", "cs_5_0",
                              D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err)))
            throw std::runtime_error(std::format("skinning shader: {}", err ? static_cast<const char*>(err->GetBufferPointer()) : "compile failed"));
        D3D12_ROOT_PARAMETER params[5]{};
        params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
        params[0].Constants = {0, 0, 8};
        params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[1].Descriptor = {0, 0};
        params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
        params[2].Descriptor = {1, 0};
        params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        params[3].Descriptor = {0, 0};
        params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
        params[4].Descriptor = {1, 0};
        for (auto& p : params) p.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
        D3D12_ROOT_SIGNATURE_DESC rs{5, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
        ComPtr<ID3DBlob> blob;
        check_hr(D3D12SerializeRootSignature(&rs, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err), "skinning root signature");
        check_hr(gpu.device()->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&skin_root_)),
                 "skinning root signature");
        D3D12_COMPUTE_PIPELINE_STATE_DESC pd{};
        pd.pRootSignature = skin_root_.Get();
        pd.CS = {code->GetBufferPointer(), code->GetBufferSize()};
        check_hr(gpu.device()->CreateComputePipelineState(&pd, IID_PPV_ARGS(&skin_pso_)), "skinning pipeline");
        return true;
    } catch (const std::exception& ex) {
        skin_pipeline_failed_ = true;
        notes_.push_back(std::format("GPU skinning unavailable, posing on the CPU: {}", ex.what()));
        return false;
    }
}

void StaticMeshScene::update_skin(Gpu& gpu, ID3D12GraphicsCommandList* cl) {
    skin_dirty_ = false;
    const uint32_t slot = skin_frame_++ % Gpu::kFramesInFlight;
    struct Mat { float m[12]; };  // rows: rotation * scale | translation
    auto matrices_of = [](const ModelSkinPose& pose) {
        std::vector<Mat> mats;
        mats.reserve(pose.bones.size());
        for (const auto& t : pose.bones) {
            const float x = t.rotation[0], y = t.rotation[1], z = t.rotation[2], w = t.rotation[3], s = t.scale;
            mats.push_back({{(1 - 2 * (y * y + z * z)) * s, 2 * (x * y - z * w) * s, 2 * (x * z + y * w) * s, t.translation[0],
                             2 * (x * y + z * w) * s, (1 - 2 * (x * x + z * z)) * s, 2 * (y * z - x * w) * s, t.translation[1],
                             2 * (x * z - y * w) * s, 2 * (y * z + x * w) * s, (1 - 2 * (x * x + y * y)) * s, t.translation[2]}});
        }
        return mats;
    };
    using PoseMap = std::unordered_map<TagHash, std::vector<Mat>>;
    PoseMap matrices;
    for (const auto& pose : skin_poses_) matrices[pose.model] = matrices_of(pose);
    std::vector<PoseMap> actor_matrices(actors_.size());
    for (size_t a = 0; a < actors_.size(); ++a)
        if (actors_[a].rows && (a >= actor_in_view_.size() || actor_in_view_[a]))
            for (const auto& pose : actors_[a].poses)
                if (!pose.bones.empty()) actor_matrices[a][pose.model] = matrices_of(pose);
    std::vector<std::vector<Mat>> curtain_matrices(curtains_.size());
    for (size_t i = 0; i < curtains_.size(); ++i)
        if (!curtains_[i].pose.bones.empty()) curtain_matrices[i] = matrices_of(curtains_[i].pose);
    struct Job { BufferSet* set; const std::vector<Mat>* mats; uint32_t* dst; };
    std::vector<Job> jobs, gpu_jobs;
    const D3D12_RANGE none{0, 0};
    for (auto& set : sets_) {
        if (!set.skin_upload[0] && !set.skin_src) continue;
        const PoseMap* source = &matrices;
        if (set.actor >= 0) {
            if (!actors_[size_t(set.actor)].rows) continue;  // hidden: not drawn
            if (size_t(set.actor) < actor_in_view_.size() && !actor_in_view_[size_t(set.actor)]) continue;  // far off-screen
            source = &actor_matrices[size_t(set.actor)];
        }
        const auto pose = source->find(set.model);
        const std::vector<Mat>* mats = pose == source->end() ? nullptr : &pose->second;
        if (set.curtain >= 0 && !curtain_matrices[size_t(set.curtain)].empty())
            mats = &curtain_matrices[size_t(set.curtain)];
        const bool posed = mats != nullptr;
        if (!posed && !set.skin_posed && set.skin_readable) continue;
        set.skin_posed = posed;
        if (set.skin_src) {
            gpu_jobs.push_back({&set, mats, nullptr});
            continue;
        }
        uint32_t* dst = nullptr;
        check_hr(set.skin_upload[slot]->Map(0, &none, reinterpret_cast<void**>(&dst)), "map skin upload");
        jobs.push_back({&set, mats, dst});
    }
    if (!gpu_jobs.empty()) {
        // One batch of transitions in, the dispatches, one batch out.
        constexpr auto kRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        std::vector<D3D12_RESOURCE_BARRIER> in, out;
        auto transition = [](ID3D12Resource* r, D3D12_RESOURCE_STATES from, D3D12_RESOURCE_STATES to) {
            D3D12_RESOURCE_BARRIER b{};
            b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b.Transition = {r, D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, from, to};
            return b;
        };
        for (const auto& job : gpu_jobs) {
            BufferSet& set = *job.set;
            if (!set.skin_src_ready) in.push_back(transition(set.skin_src.Get(), D3D12_RESOURCE_STATE_COPY_DEST, kRead));
            set.skin_src_ready = true;
            const auto from = set.skin_readable ? kRead : D3D12_RESOURCE_STATE_COPY_DEST;
            in.push_back(transition(set.skin_pos.Get(), from, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
            in.push_back(transition(set.skin_normal.Get(), from, D3D12_RESOURCE_STATE_UNORDERED_ACCESS));
            out.push_back(transition(set.skin_pos.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRead));
            out.push_back(transition(set.skin_normal.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS, kRead));
            set.skin_readable = true;
        }
        cl->ResourceBarrier(UINT(in.size()), in.data());
        cl->SetComputeRootSignature(skin_root_.Get());
        cl->SetPipelineState(skin_pso_.Get());
        for (const auto& job : gpu_jobs) {
            const BufferSet& set = *job.set;
            const uint32_t n = uint32_t(set.skin.bones.size());
            D3D12_GPU_VIRTUAL_ADDRESS mats = set.skin_src->GetGPUVirtualAddress();
            uint32_t bones = 0;
            if (job.mats && !job.mats->empty()) {
                const size_t bytes = job.mats->size() * sizeof(Mat);
                const auto upload = gpu.dynamic(bytes);
                std::memcpy(upload.cpu, job.mats->data(), bytes);
                mats = upload.gpu;
                bones = uint32_t(job.mats->size());
            }
            const float inv_range = 1.0f / set.skin_range;
            uint32_t constants[8] = {n, bones, std::bit_cast<uint32_t>(inv_range), job.mats ? 1u : 0u,
                                     std::bit_cast<uint32_t>(set.skin_pack_offset.x), std::bit_cast<uint32_t>(set.skin_pack_offset.y),
                                     std::bit_cast<uint32_t>(set.skin_pack_offset.z), 0};
            cl->SetComputeRoot32BitConstants(0, 8, constants, 0);
            cl->SetComputeRootShaderResourceView(1, set.skin_src->GetGPUVirtualAddress());
            cl->SetComputeRootShaderResourceView(2, mats);
            cl->SetComputeRootUnorderedAccessView(3, set.skin_pos->GetGPUVirtualAddress());
            cl->SetComputeRootUnorderedAccessView(4, set.skin_normal->GetGPUVirtualAddress());
            cl->Dispatch((n + 63) / 64, 1, 1);
        }
        cl->ResourceBarrier(UINT(out.size()), out.data());
    }
    if (Profile::instance().enabled()) {
        size_t verts = 0, actor_jobs = 0;
        for (const auto& j : jobs) verts += j.set->skin.bones.size(), actor_jobs += j.set->actor >= 0;
        Profile::instance().count("skin.jobs", jobs.size());
        Profile::instance().count("skin.actor_jobs", actor_jobs);
        Profile::instance().count("skin.vertices", verts);
        for (const auto v : actor_in_view_) Profile::instance().count(v == 1 ? "skin.actor_in_view" : v == 2 ? "skin.actor_near" : "skin.actor_far");
    }
    // A few actor models hold most of the vertices: split every set into fixed chunks so all
    // workers share the frame's skinning instead of waiting on the largest set.
    constexpr size_t kSkinChunk = 4096;
    struct Chunk { uint32_t job; uint32_t first, end; };
    std::vector<Chunk> chunks;
    for (uint32_t j = 0; j < jobs.size(); ++j) {
        const auto& set = *jobs[j].set;
        const size_t n = set.skin.bones.size();
        // The first upload writes every vertex; later frames only the ones the drawn parts use.
        const bool all = set.skin_ranges.empty() || !set.skin_readable;
        const std::pair<uint32_t, uint32_t> whole{0, uint32_t(n)};
        for (const auto& [lo, hi] : all ? std::span(&whole, 1) : std::span(set.skin_ranges))
            for (size_t first = lo; first < hi; first += kSkinChunk)
                chunks.push_back({j, uint32_t(first), uint32_t(std::min<size_t>(hi, first + kSkinChunk))});
    }
    WorkerPool::instance().parallel_for(chunks.size(), [&](size_t c) {
        const auto [j, first, end] = chunks[c];
        const BufferSet& set = *jobs[j].set;
        const std::vector<Mat>* mats = jobs[j].mats;
        uint32_t* dst = jobs[j].dst;
        const size_t n = set.skin.bones.size();
        const float inv_range = 1.0f / set.skin_range;
        if (set.float_vertices) {  // 48-byte float vertices, rewritten whole (position, normal, tangent)
            float* out = reinterpret_cast<float*>(dst);
            for (size_t i = first; i < end; ++i) {
                float f[12];
                std::memcpy(f, set.vb0_cpu.data() + i * 48, sizeof(f));
                if (mats) {
                    float m[12]{};
                    float total = 0;
                    for (int k = 0; k < 4; ++k) {
                        const float wk = set.skin.weights[i][k];
                        const uint16_t bk = set.skin.bones[i][k];
                        if (wk <= 0 || bk >= mats->size()) continue;
                        for (int c = 0; c < 12; ++c) m[c] += (*mats)[bk].m[c] * wk;
                        total += wk;
                    }
                    if (total > 0) {
                        for (int base : {0, 4, 8}) {
                            const float w1 = base == 0 ? 1.0f : 0.0f, a = f[base], b = f[base + 1], c = f[base + 2];
                            f[base] = m[0] * a + m[1] * b + m[2] * c + m[3] * w1;
                            f[base + 1] = m[4] * a + m[5] * b + m[6] * c + m[7] * w1;
                            f[base + 2] = m[8] * a + m[9] * b + m[10] * c + m[11] * w1;
                        }
                        for (int base : {4, 8}) {
                            const float len = std::sqrt(f[base] * f[base] + f[base + 1] * f[base + 1] + f[base + 2] * f[base + 2]);
                            if (len > 0) f[base] /= len, f[base + 1] /= len, f[base + 2] /= len;
                        }
                    }
                }
                std::memcpy(out + i * 12, f, sizeof(f));
            }
            return;
        }
        for (size_t i = first; i < end; ++i) {
            const uint8_t* v = set.vb0_cpu.data() + i * 24;
            V3 p{s16(v) * set.skin_scale.x + set.skin_offset.x, s16(v + 2) * set.skin_scale.y + set.skin_offset.y,
                 s16(v + 4) * set.skin_scale.z + set.skin_offset.z};
            V3 nr{s16(v + 8), s16(v + 10), s16(v + 12)}, tg{s16(v + 16), s16(v + 18), s16(v + 20)};
            if (mats) {
                float m[12]{};
                float total = 0;
                for (int k = 0; k < 4; ++k) {
                    const float wk = set.skin.weights[i][k];
                    const uint16_t bk = set.skin.bones[i][k];
                    if (wk <= 0 || bk >= mats->size()) continue;
                    for (int c = 0; c < 12; ++c) m[c] += (*mats)[bk].m[c] * wk;
                    total += wk;
                }
                if (total > 0) {
                    auto xf = [&](V3 a, float w1) {
                        return V3{m[0] * a.x + m[1] * a.y + m[2] * a.z + m[3] * w1, m[4] * a.x + m[5] * a.y + m[6] * a.z + m[7] * w1,
                                  m[8] * a.x + m[9] * a.y + m[10] * a.z + m[11] * w1};
                    };
                    p = xf(p, 1);
                    nr = xf(nr, 0);
                    tg = xf(tg, 0);
                }
            }
            pack_skin_vertex((p - set.skin_pack_offset) * inv_range, normalize(nr), normalize(tg), dst + i * 2, dst + n * 2 + i * 2);
        }
    });

    constexpr auto kRead = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    for (const auto& job : jobs) {
        BufferSet& set = *job.set;
        const size_t n = set.skin.bones.size();
        ID3D12Resource* upload = set.skin_upload[slot].Get();
        upload->Unmap(0, nullptr);
        if (set.float_vertices) {
            constexpr auto kVertex = D3D12_RESOURCE_STATE_VERTEX_AND_CONSTANT_BUFFER;
            ID3D12Resource* vb = set.vb0.resource.Get();
            if (set.skin_readable) Gpu::barrier(cl, vb, kVertex, D3D12_RESOURCE_STATE_COPY_DEST);
            cl->CopyBufferRegion(vb, 0, upload, 0, n * 48);
            Gpu::barrier(cl, vb, D3D12_RESOURCE_STATE_COPY_DEST, kVertex);
            set.skin_readable = true;
            continue;
        }
        if (set.skin_readable) {
            Gpu::barrier(cl, set.skin_pos.Get(), kRead, D3D12_RESOURCE_STATE_COPY_DEST);
            Gpu::barrier(cl, set.skin_normal.Get(), kRead, D3D12_RESOURCE_STATE_COPY_DEST);
        }
        cl->CopyBufferRegion(set.skin_pos.Get(), 0, upload, 0, n * 8);
        cl->CopyBufferRegion(set.skin_normal.Get(), 0, upload, n * 8, n * 8);
        Gpu::barrier(cl, set.skin_pos.Get(), D3D12_RESOURCE_STATE_COPY_DEST, kRead);
        Gpu::barrier(cl, set.skin_normal.Get(), D3D12_RESOURCE_STATE_COPY_DEST, kRead);
        set.skin_readable = true;
    }
}

uint32_t StaticMeshScene::add_actor(Gpu& gpu, const PreparedMesh& mesh, const std::vector<std::vector<InputElement>>& layouts) {
    if (dynamic_) throw std::runtime_error("actors belong in a map scene");
    const uint32_t id = uint32_t(actors_.size());
    actors_.emplace_back();
    adding_actor_ = int32_t(id);
    struct Done {
        int32_t& adding;
        ~Done() { adding = -1; }
    } done{adding_actor_};
    const std::array<float, 12> identity{1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0};
    PreparedMesh root = mesh;
    bool calm_compiler_cape = false;
    if (root.tag == kCompilerModel.in(root.direct_tfx)) {
        for (auto& group : root.groups) {
            auto& ps = group.ps_material;
            // Both passes threshold the cape hem against a mask. Their TFX expressions
            // multiply frac(frame time) by this constant to scroll the mask vertically.
            const auto scroll = ps.shader == AssetTag{0x80A96FC2, 0x80A62827}.in(root.direct_tfx) ? 0x28u
                : ps.shader == AssetTag{0x80A9704E, 0x80A628A2}.in(root.direct_tfx) ? 0x02u : UINT32_MAX;
            if (scroll < ps.constants.size()) {
                ps.constants[scroll] = {};
                calm_compiler_cape = true;
            }
        }
    }
    auto parts = std::move(root.attachments);
    root.attachments.clear();
    const auto prune = [&] { std::erase_if(actors_[id].sets, [&](uint32_t set) { return set >= sets_.size(); }); };
    try {
        add_mesh(gpu, std::move(root), layouts, std::span(&identity, 1));
        if (calm_compiler_cape)
            material_externs_->note_estimate("Compiler at rest: fixed hem mask and no moving surface detail",
                                             "resting values inferred from the cape pixel shaders");
        if (calm_compiler_cape)
            material_externs_->note_estimate("Compiler at rest: hanging cape chains follow the pelvis",
                                             "the original bind shape supplies the lower cape while idle; cloth simulation is unresolved");
        if (mesh.tag == kCompilerModel.in(mesh.direct_tfx))
            material_externs_->note_estimate("Compiler at rest: silver armor and half-strength green core",
                                             "0x5B7CD2A2 = 0 and 0x6057A3B9 = 0.875 select the original material paths");
    } catch (...) {
        prune();
        throw;
    }
    for (auto& part : parts) {
        if (part.animation_equipment) continue;  // held equipment follows the clip: not placed
        const TagHash part_tag = part.tag;
        try {
            add_mesh(gpu, std::move(part), layouts, std::span(&identity, 1));
        } catch (const std::exception& ex) {
            prune();
            notes_.push_back(std::format("actor {} part {}: {}", id, part_tag.str(), ex.what()));
        }
    }
    gpu.flush();
    return id;
}

std::vector<V3> StaticMeshScene::actor_points(uint32_t actor, const std::vector<ModelSkinPose>& poses, size_t stride) const {
    struct BoneTransform {
        V3 row_x, row_y, row_z;
        V3 translation;
        float scale;
    };
    std::vector<V3> out;
    std::vector<BoneTransform> transforms;
    for (const auto index : actors_.at(actor).sets) {
        const auto& set = sets_[index];
        if (set.skin.bones.empty() || set.float_vertices || set.vb0_cpu.size() < set.skin.bones.size() * 24) continue;
        const auto pose = std::ranges::find(poses, set.model, &ModelSkinPose::model);
        if (pose == poses.end()) continue;
        transforms.clear();
        transforms.reserve(pose->bones.size());
        for (const auto& bone : pose->bones) {
            const auto [x, y, z, w] = bone.rotation;
            transforms.push_back({
                {1 - 2 * (y * y + z * z), 2 * (x * y - z * w), 2 * (x * z + y * w)},
                {2 * (x * y + z * w), 1 - 2 * (x * x + z * z), 2 * (y * z - x * w)},
                {2 * (x * z - y * w), 2 * (y * z + x * w), 1 - 2 * (x * x + y * y)},
                {bone.translation[0], bone.translation[1], bone.translation[2]},
                bone.scale});
        }
        // Only the vertices of the drawn parts: the other LODs' vertices share the stream.
        const std::pair<uint32_t, uint32_t> whole{0, uint32_t(set.skin.bones.size())};
        const auto ranges = set.skin_ranges.empty() ? std::span(&whole, 1) : std::span(set.skin_ranges);
        const size_t step = std::max<size_t>(stride, 1);
        for (const auto& [lo, hi] : ranges)
        for (size_t i = lo + (step - lo % step) % step; i < hi; i += step) {
            const uint8_t* v = set.vb0_cpu.data() + i * 24;
            const V3 p{s16(v) * set.skin_scale.x + set.skin_offset.x, s16(v + 2) * set.skin_scale.y + set.skin_offset.y,
                       s16(v + 4) * set.skin_scale.z + set.skin_offset.z};
            V3 sum{0, 0, 0};
            float total = 0;
            for (int k = 0; k < 4; ++k) {
                const float wk = set.skin.weights[i][k];
                const uint16_t bk = set.skin.bones[i][k];
                if (wk <= 0 || bk >= transforms.size()) continue;
                const auto& bone = transforms[bk];
                sum.x += wk * (dot(bone.row_x, p) * bone.scale + bone.translation.x);
                sum.y += wk * (dot(bone.row_y, p) * bone.scale + bone.translation.y);
                sum.z += wk * (dot(bone.row_z, p) * bone.scale + bone.translation.z);
                total += wk;
            }
            if (total > 0) out.push_back(V3{sum.x / total, sum.y / total, sum.z / total});
        }
    }
    return out;
}

std::optional<float> StaticMeshScene::actor_lowest(uint32_t actor, const std::vector<ModelSkinPose>& poses) const {
    // Every 4th vertex of the actor's skinned sets, posed as update_skin does (object space).
    std::optional<float> lowest;
    for (const auto index : actors_.at(actor).sets) {
        const auto& set = sets_[index];
        if (set.skin.bones.empty() || set.float_vertices || set.vb0_cpu.size() < set.skin.bones.size() * 24) continue;
        const auto pose = std::ranges::find(poses, set.model, &ModelSkinPose::model);
        if (pose == poses.end()) continue;
        const auto& bones = pose->bones;
        for (size_t i = 0; i < set.skin.bones.size(); i += 4) {
            const uint8_t* v = set.vb0_cpu.data() + i * 24;
            const V3 p{s16(v) * set.skin_scale.x + set.skin_offset.x, s16(v + 2) * set.skin_scale.y + set.skin_offset.y,
                       s16(v + 4) * set.skin_scale.z + set.skin_offset.z};
            float z = 0, total = 0;
            for (int k = 0; k < 4; ++k) {
                const float wk = set.skin.weights[i][k];
                const uint16_t bk = set.skin.bones[i][k];
                if (wk <= 0 || bk >= bones.size()) continue;
                const auto& t = bones[bk];
                const float x = t.rotation[0], y = t.rotation[1], qz = t.rotation[2], w = t.rotation[3], s = t.scale;
                z += wk * ((2 * (x * qz - y * w) * p.x + 2 * (y * qz + x * w) * p.y + (1 - 2 * (x * x + y * y)) * p.z) * s + t.translation[2]);
                total += wk;
            }
            if (total <= 0) continue;
            z /= total;
            if (!lowest || z < *lowest) lowest = z;
        }
    }
    return lowest;
}

void StaticMeshScene::set_actor(uint32_t actor, const std::optional<std::array<float, 12>>& rows, std::vector<ModelSkinPose> poses) {
    auto& a = actors_.at(actor);
    const bool was_visible = a.rows.has_value();
    a.rows = rows;
    a.poses = std::move(poses);
    for (const auto index : a.sets) {
        auto& set = sets_[index];
        set.instances = rows ? 1 : 0;
        if (!rows) continue;
        auto world = *rows;
        const auto pose = std::ranges::find(a.poses, set.model, &ModelSkinPose::model);
        if (pose != a.poses.end() && pose->placement) {
            const auto object = transform_rows(*pose->placement);
            for (size_t r = 0; r < 12; r += 4) {
                for (size_t c = 0; c < 4; ++c)
                    world[r + c] = (*rows)[r] * object[c] + (*rows)[r + 1] * object[4 + c] + (*rows)[r + 2] * object[8 + c];
                world[r + 3] += (*rows)[r + 3];
            }
        }
        set.actor_previous_rows = was_visible && !set.placements.empty() ? set.placements.front() : world;
        set.placements.assign(1, world);
    }
    skin_dirty_ = skinned_;
}

void StaticMeshScene::set_actor_channels(uint32_t actor, const ChannelValues& values) {
    for (const auto index : actors_.at(actor).sets) {
        auto& set = sets_[index];
        auto merged = std::make_shared<ChannelValues>(set.model_channels ? *set.model_channels : ChannelValues{});
        for (const auto& [h, v] : values) (*merged)[h] = v;
        set.actor_channels = std::move(merged);
    }
}

void StaticMeshScene::set_patrol_drones_active(bool active) {
    if (patrol_drones_active_ == active) return;
    patrol_drones_active_ = active;
    ++shadow_generation_;
    ++static_shadow_generation_;
}

size_t StaticMeshScene::update_curtains(V3 eye, float dt) {
    const V3 past_eye = std::exchange(curtain_eye_, eye).value_or(eye);
    const V3 movement = eye - past_eye;
    const bool moved = dot(movement, movement) > 0.000001f && dot(movement, movement) < 16;
    const float relaxation = std::exp(-std::clamp(dt, 0.0f, 0.1f) * 6.0f);
    size_t contacts = 0;
    for (auto& curtain : curtains_) {
        const auto& rows = curtain.rows;
        const V3 origin{rows[3], rows[7], rows[11]};
        const auto offset = eye - origin;
        const bool was_bent = !curtain.pose.bones.empty();
        if (!was_bent && (!moved || dot(offset, offset) > 100)) continue;
        const V3 x{rows[0], rows[4], rows[8]}, y{rows[1], rows[5], rows[9]}, z{rows[2], rows[6], rows[10]};
        const float scale_sq = dot(x, x);
        if (scale_sq < 1e-6f) continue;
        const float local_x = dot(offset, x) / scale_sq;
        const float old_x = dot(past_eye - origin, x) / scale_sq;
        const float dx = local_x - old_x;
        const float along = std::abs(dx) > 0.001f ? std::clamp(-old_x / dx, 0.0f, 1.0f) : 1.0f;
        const auto contact = past_eye + movement * along - origin;
        const float contact_y = dot(contact, y) / scale_sq, contact_z = dot(contact, z) / scale_sq;
        const bool touch = moved && std::abs(dx) > 0.001f && std::abs(old_x + along * dx) < 0.45f;
        const auto& sk = *curtain.skeleton;
        bool bent = false, changed = false;
        for (size_t b = 1; b < curtain.angles.size(); ++b) {
            if (sk.parents[b] != 0) continue;
            const auto& hinge = sk.bind[b].translation;
            const float old = curtain.angles[b];
            float angle = old * relaxation;
            if (touch && contact_z <= hinge[2] + 0.2f && contact_z >= hinge[2] - 2.9f) {
                const float influence = std::max(0.0f, 1.0f - std::abs(contact_y - hinge[1]) / 0.55f);
                if (influence > 0) {
                    angle = std::copysign(std::max(std::abs(angle), 0.85f * influence), -dx);
                    ++contacts;
                }
            }
            curtain.angles[b] = std::abs(angle) > 0.002f ? angle : 0.0f;
            changed |= old != curtain.angles[b];
            bent |= curtain.angles[b] != 0;
        }
        if (!changed) continue;
        skin_dirty_ = true;
        ++shadow_generation_;
        if (!bent) {
            curtain.pose.bones.clear();
            continue;
        }
        auto& pose = curtain.pose.bones;
        pose.resize(curtain.angles.size());
        for (size_t b = 1; b < pose.size(); ++b) {
            const int parent = sk.parents[b];
            if (parent != 0) {
                if (parent > 0 && size_t(parent) < b) pose[b] = pose[size_t(parent)];
                continue;
            }
            BoneTransform rotation, pivot;
            rotation.rotation = {0, std::sin(curtain.angles[b] * 0.5f), 0, std::cos(curtain.angles[b] * 0.5f)};
            pivot.translation = sk.bind[b].translation;
            pose[b] = pivot * rotation * inverse(pivot);
        }
    }
    return contacts;
}

// This frame's object constants of every visible actor: its model's own constants with the
// world transform (rows 0-3) and the previous frame's (rows 8-11, motion vectors).
void StaticMeshScene::bind_actor_constants(Gpu& gpu) {
    for (const auto& a : actors_) {
        if (!a.rows) continue;
        for (const auto index : a.sets) {
            auto& set = sets_[index];
            PlacementConstants constants = set.actor_constants;
            auto put = [&](size_t first, const std::array<float, 12>& p) {
                auto& cb = constants.values;
                cb[first + 0] = {p[0], p[4], p[8], 0};
                cb[first + 1] = {p[1], p[5], p[9], 0};
                cb[first + 2] = {p[2], p[6], p[10], 0};
                cb[first + 3] = {p[3], p[7], p[11], 1};
            };
            put(0, set.placements.front());
            put(8, set.actor_previous_rows);
            const auto alloc = gpu.dynamic(sizeof(PlacementConstants));
            std::memcpy(alloc.cpu, &constants, sizeof(PlacementConstants));
            set.object_cb.gpu = alloc.gpu;
        }
    }
}

uint32_t StaticMeshScene::item_instances(const Item& it) const {
    if (it.failed) return 0;
    if (it.decal_volume) return it.decal_visible ? it.decal_volume->count : 0;
    if (it.light_grid && !it.light_grid_ready) return 0;
    const auto& set = sets_[it.buffers];
    if (set.equipment && !set.equipment->current) return 0;
    if (set.cull == UINT32_MAX) return set.instances;
    const auto& group = cull_groups_[set.cull].views[visibility_pass_];
    if (it.dynamic) return group.visible;
    uint32_t lods = it.lod_mask & group.visible_lods;
    if (!lods) return 0;
    if (lods == group.visible_lods) return group.visible;
    uint32_t n = 0;
    for (; lods; lods &= lods - 1)
        n += group.count[std::countr_zero(lods)];
    return n;
}

std::array<size_t, 3> StaticMeshScene::visibility_counts() const {
    std::array<size_t, 3> counts{};
    for (const auto& group : cull_groups_) {
        const auto& view = group.views[visibility_pass_];
        if (group.dynamic) counts[2] += view.visible;
        else if (view.visible) {
            counts[0] += view.visible;
            counts[1] += view.count[0];
        }
    }
    return counts;
}

bool StaticMeshScene::has_visible_light_grid() const {
    return std::any_of(transparent_items_.begin(), transparent_items_.end(), [&](size_t index) {
        const auto& item = items_[index];
        if (!item.light_grid || item.failed) return false;
        const auto& set = sets_[item.buffers];
        if (set.cull == UINT32_MAX) return set.instances != 0;
        const auto& group = cull_groups_[set.cull].views[visibility_pass_];
        if (item.dynamic) return group.visible != 0;
        return (group.visible_lods & item.lod_mask) != 0;
    });
}

// Actors are moved every frame and are not in the cull groups. Their bounds are the placement
// origin with the model's skinning pack range (the half extent of its posed vertices) doubled.
void StaticMeshScene::cull_actors(const ViewMatrices& vm) {
    actor_in_view_.assign(actors_.size(), 1);
    if (!map_geometry_ || vm.ortho > 0) return;
    const float kx = std::sqrt(vm.fx * vm.fx + 1), ky = std::sqrt(vm.fy * vm.fy + 1);
    constexpr float kShadowRange = 40;  // off-screen actors closer than this keep posing for the sun shadow
    for (size_t a = 0; a < actors_.size(); ++a) {
        const auto& actor = actors_[a];
        if (!actor.rows || actor.sets.empty()) continue;
        float r = 2;
        for (const auto index : actor.sets) r = std::max(r, sets_[index].skin_range * 2 + 0.5f);
        const auto& m = *actor.rows;
        const V3 d{m[3] - vm.eye.x, m[7] - vm.eye.y, m[11] - vm.eye.z};
        const float z = dot(d, vm.fwd);
        const float x = std::abs(dot(d, vm.right)), y = std::abs(dot(d, vm.up));
        const bool outside = z < -r || x * vm.fx > std::max(0.0f, z) * 1.05f + r * kx || y * vm.fy > std::max(0.0f, z) * 1.05f + r * ky;
        if (outside) actor_in_view_[a] = dot(d, d) < (kShadowRange + r) * (kShadowRange + r) ? 2 : 0;
    }
}

void StaticMeshScene::rebuild_visibility(const ViewMatrices& vm, uint32_t height, bool shadow) {
    // Test the bounds against the projection. Leave room for subpixel camera jitter.
    const float kx = std::sqrt(vm.fx * vm.fx + 1), ky = std::sqrt(vm.fy * vm.fy + 1);
    const float half_h = 0.5f * float(std::max(1u, height));
    const float margin_y = 2.0f / half_h, margin_x = margin_y * vm.fx / vm.fy;
    const float far_z = vm.proj.c[2][2] < 0 ?
        -vm.proj.c[3][2] / vm.proj.c[2][2] : INFINITY;
    auto outside = [&](const float4& s, float& z) {
        const V3 d{s[0] - vm.eye.x, s[1] - vm.eye.y, s[2] - vm.eye.z};
        const float r = s[3];
        z = dot(d, vm.fwd);
        if (z < -r || z - r > far_z) return true;
        const float x = std::abs(dot(d, vm.right)), y = std::abs(dot(d, vm.up));
        if (vm.ortho > 0) return x - r > vm.ortho || y - r > vm.ortho;
        return x * vm.fx > std::max(0.0f, z) * (1 + margin_x) + r * kx ||
               y * vm.fy > std::max(0.0f, z) * (1 + margin_y) + r * ky;
    };
    if (!shadow)
        for (const size_t index : projected_decal_items_) {
            auto& item = items_[index];
            float z = 0;
            item.decal_visible = !map_geometry_ || !outside(item.decal_volume->sphere, z);
        }
    auto& visible = visibility_[visibility_pass_];
    visible.opaque.clear();
    visible.blended.clear();
    visible.static_indices.clear();
    visible.static_groups.clear();
    visible.static_shadow_ready = false;
    const bool moving_only = visibility_pass_ == MovingShadowVisibility;
    // Each group is tested on the worker pool into its own lists; the streams are then gathered
    // in group order, so the result does not depend on the threads.
    auto test_group = [&](size_t group_index) {
        auto& group = cull_groups_[group_index];
        auto& view = group.views[visibility_pass_];
        view.visible = 0;
        view.visible_lods = 0;
        if (group.patrol_start && patrol_drones_active_) return;
        if (shadow && !group.dynamic && !group.authored_shadow) return;
        float z = 0;
        if (outside(group.bounds, z)) return;
        view.visible_depths.clear();
        view.visible_placements.clear();
        view.visible_indices.clear();
        view.first = {};
        view.count = {};
        const uint32_t levels = group.levels ? group.levels : 1u;
        const bool single_lod = std::has_single_bit(levels);
        const bool need_depth = group.has_transparency && !shadow;
        thread_local std::array<std::vector<uint32_t>, 8> lod_scratch;
        auto& cull_scratch = lod_scratch;
        if (!group.dynamic && !single_lod)
            for (auto& v : cull_scratch) v.clear();
        const auto test_placement = [&](uint32_t index) {
            const auto& sp = group.spheres[index];
            if (group.spheres.size() != 1 && outside(sp, z)) return;
            const float r = sp[3];
            const float projected = vm.ortho > 0 ? r / vm.ortho : r * vm.fy / std::max(z - r, 1e-4f);
            bool near_camera = false;
            float min_px = 1.25f;
            if (vm.ortho == 0) {
                const auto delta = V3{sp[0], sp[1], sp[2]} - vm.eye;
                const float d2 = dot(delta, delta);
                near_camera = d2 <= (25 + r) * (25 + r);
                if (d2 > (40 + r) * (40 + r)) min_px = 1.8f;
            }
            if (!near_camera && projected * half_h < min_px) return;
            ++view.visible;
            if (group.dynamic) {
                view.visible_placements.push_back(index);
                return;
            }
            if (single_lod) {
                view.visible_indices.push_back(index);
                if (need_depth)
                    view.visible_depths.push_back(dot(V3{sp[0], sp[1], sp[2]} - vm.eye, vm.fwd));
                return;
            }
            const float px = projected * (vm.ortho > 0 ? half_h : 540.0f);
            // Each coarser authored LOD takes over below the next projected radius (1080p px). Most
            // meshes author two (categories 1 and 2), so the second one only replaces the first once
            // the object is a few dozen pixels tall (推定; the engine's switch distances are unknown).
            cull_scratch[visibility_lod(group.levels, px, near_camera)].push_back(index);
        };
        if (group.chunk_bounds.empty()) {
            for (uint32_t index = 0; index < group.spheres.size(); ++index) test_placement(index);
        } else {
            for (uint32_t chunk = 0; chunk < group.chunk_bounds.size(); ++chunk) {
                if (outside(group.chunk_bounds[chunk], z)) continue;
                const uint32_t first = chunk * CullGroup::kChunkSize;
                const uint32_t end = std::min(first + CullGroup::kChunkSize, uint32_t(group.spheres.size()));
                for (uint32_t index = first; index < end; ++index) test_placement(index);
            }
        }
        if (!view.visible || group.dynamic) return;
        if (single_lod) {
            view.visible_lods = uint8_t(levels);
            view.count[std::countr_zero(levels)] = view.visible;
            return;
        }
        uint32_t first = 0;
        for (size_t l = 0; l < view.count.size(); ++l) {
            view.first[l] = first;
            view.count[l] = uint32_t(cull_scratch[l].size());
            if (cull_scratch[l].empty()) continue;
            view.visible_lods |= uint8_t(1u << l);
            view.visible_indices.insert(view.visible_indices.end(), cull_scratch[l].begin(), cull_scratch[l].end());
            if (need_depth)
                for (uint32_t i : cull_scratch[l]) {
                    const auto& s = group.spheres[i];
                    view.visible_depths.push_back(dot(V3{s[0], s[1], s[2]} - vm.eye, vm.fwd));
                }
            first += view.count[l];
        }
    };
    const size_t group_count = moving_only ? moving_shadow_groups_.size() : cull_groups_.size();
    const auto group_at = [&](size_t i) { return moving_only ? moving_shadow_groups_[i] : uint32_t(i); };
    WorkerPool::instance().parallel_for(group_count, [&](size_t i) { test_group(group_at(i)); }, 256);
    for (size_t i = 0; i < group_count; ++i) {
        const uint32_t group_index = group_at(i);
        auto& group = cull_groups_[group_index];
        auto& view = group.views[visibility_pass_];
        if (!view.visible) continue;
        const uint8_t lods = view.visible_lods;
        if (!group.dynamic) {
            visible.static_groups.push_back(group_index);
            view.stream_offset = uint32_t(visible.static_indices.size());
            visible.static_indices.insert(visible.static_indices.end(), view.visible_indices.begin(), view.visible_indices.end());
        }
        const uint8_t stage = shadow && group.authored_shadow ? kStageShadow : 0;
        for (size_t index = group.first_item; index < group.end_item; ++index)
            if (items_[index].stage == stage && (group.dynamic || (items_[index].lod_mask & lods)) &&
                (!moving_only || moving_caster(items_[index]))) {
                visible.opaque.push_back(index);
                if (items_[index].blended) visible.blended.push_back(index);
            }
    }
    if (shadow && !map_geometry_ && !dynamic_) {
        // A standalone static asset still casts with its highest authored shadow parts.
        for (size_t i = 0; i < items_.size(); ++i)
            if (items_[i].stage == kStageShadow) visible.opaque.push_back(i);
        return;
    }
    const auto& uncullable = moving_only ? moving_shadow_uncullable_ : uncullable_opaque_;
    const size_t first_uncullable = visible.opaque.size();
    visible.opaque.insert(visible.opaque.end(), uncullable.begin(), uncullable.end());
    for (size_t index : uncullable)
        if (items_[index].blended) visible.blended.push_back(index);
    if (first_uncullable && !uncullable.empty() &&
        visible.opaque[first_uncullable - 1] > uncullable.front())
        std::inplace_merge(visible.opaque.begin(), visible.opaque.begin() + first_uncullable, visible.opaque.end());
}

void StaticMeshScene::cull(Gpu& gpu, const ViewMatrices& vm, uint32_t height, bool shadow) {
    const float far_z = vm.proj.c[2][2] < 0 ? -vm.proj.c[3][2] / vm.proj.c[2][2] : INFINITY;
    visibility_pass_ = !shadow ? CameraVisibility : shadow_filter_ == 2 ? MovingShadowVisibility : ShadowVisibility;
    auto& visible = visibility_[visibility_pass_];
    const VisibilityKey key{{vm.eye.x, vm.eye.y, vm.eye.z, vm.fwd.x, vm.fwd.y, vm.fwd.z,
                             vm.right.x, vm.right.y, vm.right.z, vm.up.x, vm.up.y, vm.up.z,
                             vm.fx, vm.fy, vm.ortho, far_z}, shadow_generation_, height};
    if (!visible.key || *visible.key != key) {
        rebuild_visibility(vm, height, shadow);
        visible.key = key;
    }
    if (!visible.static_indices.empty()) {
        const size_t bytes = visible.static_indices.size() * sizeof(uint32_t);
        const auto upload = gpu.dynamic(bytes);
        std::memcpy(upload.cpu, visible.static_indices.data(), bytes);
        for (const auto group_index : visible.static_groups) {
            const auto& group = cull_groups_[group_index];
            const auto& view = group.views[visibility_pass_];
            for (uint32_t i = 0; i < group.set_count; ++i)
                sets_[group.first_set + i].vbv[2] = {upload.gpu + uint64_t(view.stream_offset) * 4, view.visible * 4, 4};
        }
    }
}

void StaticMeshScene::render_gbuffer(Gpu& gpu, ID3D12GraphicsCommandList* cl, GBuffer& gb, const ViewMatrices& vm, bool draw_decals) {
    distortion_draws_ = 0;
    ProfileScope ps_cull("frame.gbuffer.cull");
    if (!actors_.empty()) bind_actor_constants(gpu);
    cull(gpu, vm, gb.height());
    cull_actors(vm);
    ps_cull.stop();
    ProfileScope ps_mat("frame.gbuffer.materials");
    update_materials(gpu, gb.width(), gb.height(), vm);
    ps_mat.stop();
    ProfileScope ps_skin("frame.gbuffer.skin");
    if (skin_dirty_) update_skin(gpu, cl);
    ps_skin.stop();
    ProfileScope ps_draw("frame.gbuffer.draw");
    const float clear[4] = {0, 0, 0, 0};
    for (int i = 0; i < 4; ++i) cl->ClearRenderTargetView(gb.rtv[i], clear, 0, nullptr);
    cl->ClearDepthStencilView(gb.dsv, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 0.0f, 0, 0, nullptr);
    if (items_.size() == transparent_count()) return;
    cl->OMSetRenderTargets(4, gb.rtv, FALSE, &gb.dsv);
    draw_items(gpu, cl, 0, gb.width(), gb.height(), vm);
    if (!draw_decals && !standalone_decal_) return;  // map decals never write the depth used by navigation
    const auto visible = [&](size_t i) { return item_instances(items_[i]) != 0; };
    const bool mesh_decals = std::ranges::any_of(decal_items_, visible);
    const bool projected_decals = std::ranges::any_of(projected_decal_items_, visible);
    if (!mesh_decals && !projected_decals) return;

    // The game's decals sample the underlying packed normals while updating the same G-buffer.
    if (!gb.decal_normals)
        gb.decal_normals = gpu.texture2d(gb.width(), gb.height(), GBuffer::kFormats[1], D3D12_RESOURCE_FLAG_NONE,
                                         D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, nullptr);
    cl->OMSetRenderTargets(0, nullptr, FALSE, nullptr);
    Gpu::barrier(cl, gb.rt[1].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE);
    Gpu::barrier(cl, gb.decal_normals.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_COPY_DEST);
    cl->CopyResource(gb.decal_normals.Get(), gb.rt[1].Get());
    Gpu::barrier(cl, gb.decal_normals.Get(), D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    Gpu::barrier(cl, gb.rt[1].Get(), D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    auto& ext = *material_externs_;
    ext.set_texture(0x2D, 0x08, gb.decal_normals.Get(), GBuffer::kFormats[1]);
    ext.set(0x2D, 0x30, float4{1, 1, 0, 0});
    ext.note_estimate("decal: normal-buffer pixel scale and offset (1, 1, 0, 0)", "preview uses the full-resolution G-buffer without a subrect");
    if (standalone_decal_) ext.note_estimate("standalone decal: depth from the authored decal triangles", "preview has no receiving surface");
    cl->OMSetRenderTargets(4, gb.rtv, FALSE, &gb.dsv);
    if (mesh_decals) {
        update_materials(gpu, gb.width(), gb.height(), vm, kStageDecal);
        draw_items(gpu, cl, kStageDecal, gb.width(), gb.height(), vm);
    }
    if (projected_decals) {
        constexpr auto depth_read = D3D12_RESOURCE_STATE_DEPTH_READ | D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE |
            D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
        Gpu::barrier(cl, gb.depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, depth_read);
        cl->OMSetRenderTargets(4, gb.rtv, FALSE, &gb.dsv_ro);
        ext.set_texture(0x2D, 0x00, gb.depth.Get(), GBuffer::kDepthSrvFormat);
        const float depth_scale = vm.proj.c[3][2];
        ext.set(0x2D, 0x10, float4{-vm.proj.c[2][2] / depth_scale, 1.0f / depth_scale, 0, 0});
        const float w = float(gb.width()), h = float(gb.height());
        ext.set(0x2D, 0x30, float4{w, h, 1 / w, 1 / h});
        ext.set(0x2E, 0x00, float4{0, 0, 0, 1});
        ext.set(0x2E, 0x10, float4{0, 0, 0, 1});
        ext.note_estimate("projected decal set transform: native world-space geometry defaults",
                          "per-set runtime transform fields are unresolved");
        ext.note_estimate("projected decal depth thickness: half the minimum extent of the first authored box",
                          "the original per-set TFX value is supplied by the runtime");
        update_materials(gpu, gb.width(), gb.height(), vm, kStageProjectedDecal);
        draw_items(gpu, cl, kStageProjectedDecal, gb.width(), gb.height(), vm);
        ext.set_texture(0x2D, 0x00, nullptr);
        Gpu::barrier(cl, gb.depth.Get(), depth_read, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        cl->OMSetRenderTargets(4, gb.rtv, FALSE, &gb.dsv);
    }
}

void StaticMeshScene::render_shadow(Gpu& gpu, ID3D12GraphicsCommandList* cl, SunShadow& shadow) {
    shadow.valid = false;
    if (!shadow.depth || items_.size() == transparent_count()) return;
    if (skin_dirty_) update_skin(gpu, cl);
    if (!actors_.empty()) bind_actor_constants(gpu);
    ProfileScope ps_cull("frame.shadow.cull");
    cull(gpu, shadow.vm, shadow.size, true);
    ps_cull.stop();
    ProfileScope ps_mat("frame.shadow.materials");
    update_materials(gpu, shadow.size, shadow.size, shadow.vm, 0, nullptr, true);
    ps_mat.stop();
    ProfileScope ps_draw("frame.shadow.draw");
    cl->ClearDepthStencilView(shadow.dsv, D3D12_CLEAR_FLAG_DEPTH, 0.0f, 0, 0, nullptr);
    cl->OMSetRenderTargets(0, nullptr, FALSE, &shadow.dsv);
    draw_items(gpu, cl, 0, shadow.size, shadow.size, shadow.vm, true);
    shadow.valid = true;
}

bool StaticMeshScene::moving_caster(const Item& it) const {
    const auto& set = sets_[it.buffers];
    return set.actor >= 0 || set.equipment || set.curtain >= 0 || set.skin_src || set.skin_upload[0];
}

void StaticMeshScene::index_moving_casters() {
    if (moving_casters_generation_ == static_shadow_generation_) return;
    moving_casters_generation_ = static_shadow_generation_;
    moving_shadow_items_.clear();
    moving_shadow_groups_.clear();
    moving_shadow_uncullable_.clear();
    for (size_t i = 0; i < items_.size(); ++i) {
        const auto& item = items_[i];
        if (!moving_caster(item)) continue;
        moving_shadow_items_.push_back(i);
        const uint32_t group = sets_[item.buffers].cull;
        if (group != UINT32_MAX) moving_shadow_groups_.push_back(group);
    }
    std::ranges::sort(moving_shadow_groups_);
    const auto repeated = std::ranges::unique(moving_shadow_groups_);
    moving_shadow_groups_.erase(repeated.begin(), repeated.end());
    for (const size_t i : uncullable_opaque_)
        if (moving_caster(items_[i])) moving_shadow_uncullable_.push_back(i);
}

const std::vector<size_t>& StaticMeshScene::opaque_items(bool shadow) {
    auto& view = visibility_[visibility_pass_];
    if (!shadow || shadow_filter_ != 1) return view.opaque;
    if (!view.static_shadow_ready) {
        view.static_shadow.clear();
        for (auto& part : view.static_shadow_parts) part.clear();
        for (const size_t index : view.opaque) {
            const auto& item = items_[index];
            if (!item.shadow_pso || moving_caster(item)) continue;
            view.static_shadow.push_back(index);
            view.static_shadow_parts[index % kStaticShadowParts].push_back(index);
        }
        view.static_shadow_ready = true;
    }
    return shadow_partitioned_ ? view.static_shadow_parts[shadow_part_] : view.static_shadow;
}

void StaticMeshScene::draw_shadow_layer(Gpu& gpu, ID3D12GraphicsCommandList* cl, D3D12_CPU_DESCRIPTOR_HANDLE dsv, uint32_t size,
                                        const ViewMatrices& vm, bool clear) {
    ProfileScope ps_cull("frame.shadow.cull");
    cull(gpu, vm, size, true);
    ps_cull.stop();
    ProfileScope ps_mat("frame.shadow.materials");
    update_materials(gpu, size, size, vm, 0, nullptr, true);
    ps_mat.stop();
    ProfileScope ps_draw("frame.shadow.draw");
    if (clear) cl->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 0.0f, 0, 0, nullptr);
    cl->OMSetRenderTargets(0, nullptr, FALSE, &dsv);
    draw_items(gpu, cl, 0, size, size, vm, true);
}

void StaticMeshScene::render_sun_shadow(Gpu& gpu, ID3D12GraphicsCommandList* cl, SunShadow& shadow, bool map) {
    if (map && shadow.depth && items_.size() != transparent_count() && !std::getenv("NIM_SHADOW_SINGLE")) {
        // Static casters: redrawn only when the snapped view or the scene changes (and every 2 s
        // for animated vertex shaders), 1/4 of the items per frame into the pending layer.
        if (material_externs_)
            material_externs_->note_estimate("sun shadow: map origin snapped to 4 m; static casters redrawn over 4 frames on change "
                                             "and every 2 s, moving casters every frame",
                                             "single viewer shadow map; engine cascade update schedule unknown");
        if (!shadow.static_layer.depth) shadow.make_layer(gpu, shadow.static_layer);
        if (!shadow.pending.depth) shadow.make_layer(gpu, shadow.pending);
        if (skin_dirty_) update_skin(gpu, cl);
        if (!actors_.empty()) bind_actor_constants(gpu);
        const auto same = [](const ViewMatrices& a, const ViewMatrices& b) {
            return std::equal(std::begin(a.vp_abs.c), std::end(a.vp_abs.c), std::begin(b.vp_abs.c));
        };
        const ViewMatrices target = shadow.vm;
        const float target_half = shadow.half, target_range = shadow.range;
        auto& st = shadow.static_layer;
        auto& pd = shadow.pending;
        const auto draw_static = [&](SunShadow::Layer& layer, uint32_t part, bool partitioned) {
            shadow_filter_ = 1;
            shadow_part_ = part;
            shadow_partitioned_ = partitioned;
            draw_shadow_layer(gpu, cl, layer.dsv, shadow.size, layer.vm, part == 0);
            shadow_filter_ = 0;
        };
        if (!shadow.static_ok) {  // nothing to show yet: draw it all now
            st.vm = target, st.half = target_half, st.range = target_range, st.generation = static_shadow_generation_;
            draw_static(st, 0, false);
            shadow.static_ok = true;
            shadow.static_time = material_time_;
            ++shadow.static_serial;
            shadow.pending_step = 0;
        } else {
            const bool stale = !same(st.vm, target) || st.generation != static_shadow_generation_ ||
                               material_time_ < shadow.static_time || material_time_ - shadow.static_time >= 2.0f;
            // A view that keeps moving (sun motion) still finishes each redraw; a scene change restarts it.
            if (shadow.pending_step && pd.generation != static_shadow_generation_) shadow.pending_step = 0;
            if (stale || shadow.pending_step) {
                if (shadow.pending_step == 0)
                    pd.vm = target, pd.half = target_half, pd.range = target_range, pd.generation = static_shadow_generation_;
                draw_static(pd, shadow.pending_step, true);
                if (++shadow.pending_step == kStaticShadowParts) {
                    std::swap(st, pd);
                    shadow.pending_step = 0;
                    shadow.static_time = material_time_;
                    ++shadow.static_serial;
                }
            }
        }
        // Publish: the static layer's view, its depth, then the moving casters on top.
        shadow.vm = st.vm, shadow.half = st.half, shadow.range = st.range;
        index_moving_casters();
        const bool moving = std::ranges::any_of(moving_shadow_items_, [&](size_t i) { return bool(items_[i].shadow_pso); });
        if (shadow.published != shadow.static_serial || moving) {
            D3D12_RESOURCE_BARRIER b[2]{};
            for (auto& x : b) x.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
            b[0].Transition = {st.depth.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COPY_SOURCE};
            b[1].Transition = {shadow.depth.Get(), D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES, D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_COPY_DEST};
            cl->ResourceBarrier(2, b);
            cl->CopyResource(shadow.depth.Get(), st.depth.Get());
            for (auto& x : b) std::swap(x.Transition.StateBefore, x.Transition.StateAfter);
            cl->ResourceBarrier(2, b);
            shadow.published = shadow.static_serial;
            if (moving) {
                shadow_filter_ = 2;
                draw_shadow_layer(gpu, cl, shadow.dsv, shadow.size, shadow.vm, false);
                shadow_filter_ = 0;
            }
        }
        shadow.valid = true;
        return;
    }
    if (map && material_externs_)
        material_externs_->note_estimate("sun shadow: map origin snapped to 4 m, depth refreshed at 4 Hz in a stable view",
                                        "single viewer shadow map; engine cascade update schedule unknown");
    if (map && shadow.valid && shadow.cached_sun_generation == shadow_generation_ &&
        std::equal(std::begin(shadow.cached_sun_view.c), std::end(shadow.cached_sun_view.c), std::begin(shadow.vm.vp_abs.c)) &&
        material_time_ >= shadow.cached_sun_time && material_time_ - shadow.cached_sun_time < 0.249f)
        return;
    render_shadow(gpu, cl, shadow);
    shadow.cached_sun_view = shadow.vm.vp_abs;
    shadow.cached_sun_generation = shadow_generation_;
    shadow.cached_sun_time = material_time_;
}

void StaticMeshScene::render_rain_occlusion(Gpu& gpu, ID3D12GraphicsCommandList* cl, RainOcclusion& rain, V3 center, float radius) {
    rain.valid = false;
    if (!rain.top.depth) return;
    rain.top.fit(V3{0, 0, 1}, center, radius);
    render_shadow(gpu, cl, rain.top);
    if (!rain.top.valid) return;
    rain.resolve(gpu, cl);
    // Straight down: right = +x, up = +y. u = 0.5 + (x - eye.x) / 2h, v = 0.5 - (y - eye.y) / 2h,
    // depth = (eye.z - z) / range (1 - the reversed depth the pass wrote).
    const float h2 = 2 * rain.top.half;
    const V3 e = rain.top.vm.eye;
    rain.scale = {1 / h2, -1 / h2, -1 / rain.top.range, 0};
    rain.offset = {0.5f - e.x / h2, 0.5f + e.y / h2, e.z / rain.top.range, 0};
    rain.items = items_.size();
    rain.valid = true;
}

bool StaticMeshScene::has_visible_distortion() const {
    return std::ranges::any_of(distortion_items_, [&](size_t i) { return item_instances(items_[i]) != 0; });
}

void StaticMeshScene::render_distortion(Gpu& gpu, ID3D12GraphicsCommandList* cl, uint32_t w, uint32_t h,
                                        const ViewMatrices& vm, const ExternStore& inputs) {
    distortion_draws_ = 0;
    if (!material_externs_ || !has_visible_distortion()) return;
    auto& ext = *material_externs_;
    ext.copy_block_from(ext::Atmosphere, inputs);
    ext.copy_block_from(ext::Transparent, inputs);
    ext.copy_block_from(ext::Deferred, inputs);
    ext.copy_block_from(ext::distortion(direct_materials_), inputs);
    update_materials(gpu, w, h, vm, kStageDistortion, &inputs);
    draw_items(gpu, cl, kStageDistortion, w, h, vm, false);
    for (size_t i : distortion_items_) distortion_draws_ += item_instances(items_[i]);
    ext.set_texture(ext::Deferred, 0xD8, nullptr);
}

void StaticMeshScene::render_transparent(Gpu& gpu, ID3D12GraphicsCommandList* cl, GBuffer& gb, D3D12_CPU_DESCRIPTOR_HANDLE rtv,
                                         const ViewMatrices& vm, const GameLighting& lighting) {
    if (!has_transparent()) return;
    const auto& inputs = lighting.externs();
    auto& ext = *material_externs_;
    ext.note_estimate("transparent pass order: authored sky order, then object placement depth",
                      "sky collections are stored in ascending order; engine interleaving and ties are unknown");
    ext.copy_block_from(ext::Atmosphere, inputs);
    ext.copy_block_from(ext::Transparent, inputs);
    ext.copy_block_from(ext::Deferred, inputs);
    material_exposure_ = inputs.get_f(ext::Frame, 0x1C);  // lighting's newly adapted exposure
    // Supply cb13 for this pass without freezing the scene's own frame constants next frame.
    // Reevaluate only transparents: descriptors used by recorded G-buffer/shadow draws stay intact.
    ProfileScope ps_mat("frame.transparent.materials");
    update_materials(gpu, gb.width(), gb.height(), vm, kStageTransparent, &inputs);
    ps_mat.stop();
    Gpu::barrier(cl, gb.rt[3].Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    const D3D12_CPU_DESCRIPTOR_HANDLE targets[] = {rtv, gb.null_rtv, gb.null_rtv, gb.null_rtv, gb.rtv[3]};
    cl->OMSetRenderTargets(5, targets, FALSE, &gb.dsv_ro);
    draw_items(gpu, cl, kStageTransparent, gb.width(), gb.height(), vm, false, &lighting);
    Gpu::barrier(cl, gb.rt[3].Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
}

// ---- LightingPass ---------------------------------------------------------------------------------
const char* view_mode_name(ViewMode m) {
    switch (m) {
    case ViewMode::Lit: return "Lit";
    case ViewMode::Albedo: return "Albedo (RT0)";
    case ViewMode::Normal: return "Normal (RT1)";
    case ViewMode::Smoothness: return "Smoothness (RT1 length)";
    case ViewMode::Metalness: return "Metalness (RT2.r)";
    case ViewMode::Material: return "Material params (RT2)";
    case ViewMode::Motion: return "Motion vectors (RT3)";
    default: return "?";
    }
}

namespace {

// G-buffer decode follows the game's G-buffer PS (see docs/ARCHITECTURE.md, section 6):
//   RT0.rgb albedo (linear)
//   RT1.rgb normal * (0.375 + smoothness / 8) + 0.5
//   RT2.r   metalness, RT2.g = 0.5 * (occlusion + log-encoded emission), RT2.b = 0.8 * (unknown)
//   RT3.xy  motion
// Diagnostic visualization only. Lit scenes require the original game pipelines.
constexpr const char* kLightingHlsl = R"(
cbuffer Params : register(b0) {
    float3 eye;        float exposure;
    float3 fwd;        float fx;
    float3 right;      float fy;
    float3 up;         uint mode;
    float3 sun_dir;    float sun_intensity;
    float3 sun_color;  float sky_intensity;
    float3 sky_top;    float inv_w;
    float3 sky_horizon; float inv_h;
    float3 ground;     float pad0;
    float3 bg_top;     float pad1;
    float3 bg_bottom;  float pad2;
};
Texture2D<float4> g0 : register(t0);
Texture2D<float4> g1 : register(t1);
Texture2D<float4> g2 : register(t2);
Texture2D<float4> g3 : register(t3);
Texture2D<float>  depth : register(t4);

static const float PI = 3.14159265;

float4 vs_main(uint id : SV_VertexID) : SV_Position {
    float2 uv = float2((id << 1) & 2, id & 2);
    return float4(uv * float2(2, -2) + float2(-1, 1), 0, 1);
}

float3 srgb(float3 c) {
    c = saturate(c);
    return c <= 0.0031308 ? c * 12.92 : 1.055 * pow(c, 1 / 2.4) - 0.055;
}

float4 ps_main(float4 pos : SV_Position) : SV_Target {
    int3 p = int3(pos.xy, 0);
    float2 ndc = float2(pos.x * inv_w * 2 - 1, 1 - pos.y * inv_h * 2);
    float3 ray = normalize(fwd + right * (ndc.x / fx) + up * (ndc.y / fy));
    if (depth.Load(p) <= 0) {
        float t = pos.y * inv_h;
        return float4(srgb(lerp(bg_top, bg_bottom, t)), 1);
    }
    float4 a = g0.Load(p), e = g1.Load(p), m = g2.Load(p), mv = g3.Load(p);
    float3 v = e.rgb - 0.5;
    float len = length(v);
    float3 n = len > 0 ? v / len : float3(0, 0, 1);
    float smooth = saturate((len - 0.375) * 8);
    float metal = saturate(m.r);
    float occl = m.g >= 0.5 ? 1 : saturate(m.g * 2);
    float emis_enc = m.g >= 0.5 ? m.g * 2 - 1 : 0;
    float emission = max(0, exp2((emis_enc - 0.538) / 0.0769) - 0.0078125);
    float3 albedo = max(a.rgb, 0);

    if (mode == 1) return float4(srgb(albedo), 1);
    if (mode == 2) return float4(n * 0.5 + 0.5, 1);
    if (mode == 3) return float4(smooth.xxx, 1);
    if (mode == 4) return float4(metal.xxx, 1);
    if (mode == 5) return float4(saturate(m.rgb), 1);
    if (mode == 6) return float4(saturate(mv.xy * 20 + 0.5), 0.5, 1);

    return float4(0, 0, 0, 1); // mode 0 is rejected on the CPU; diagnostics only.
}
)";

ComPtr<ID3DBlob> compile(const char* entry, const char* target) {
    ComPtr<ID3DBlob> code, err;
    HRESULT hr = D3DCompile(kLightingHlsl, std::strlen(kLightingHlsl), "nim_lighting.hlsl", nullptr, nullptr, entry,
                            target, D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &err);
    if (FAILED(hr))
        throw std::runtime_error(std::format("lighting shader: {}",
                                             err ? static_cast<const char*>(err->GetBufferPointer()) : "compile failed"));
    return code;
}

struct LightingConstants {
    V3 eye; float exposure;
    V3 fwd; float fx;
    V3 right; float fy;
    V3 up; uint32_t mode;
    V3 sun_dir; float sun_intensity;
    V3 sun_color; float sky_intensity;
    V3 sky_top; float inv_w;
    V3 sky_horizon; float inv_h;
    V3 ground; float pad0;
    V3 bg_top; float pad1;
    V3 bg_bottom; float pad2;
};

} // namespace

void LightingPass::init(Gpu& gpu) {
    ID3D12Device* dev = gpu.device();
    D3D12_DESCRIPTOR_RANGE range{D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 5, 0, 0, 0};
    D3D12_ROOT_PARAMETER params[2]{};
    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    params[0].Descriptor = {0, 0};
    params[0].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable = {1, &range};
    params[1].ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    D3D12_ROOT_SIGNATURE_DESC rsd{2, params, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_NONE};
    ComPtr<ID3DBlob> blob, err;
    check_hr(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, &err), "serialize lighting root sig");
    check_hr(dev->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&root_sig_)),
             "lighting root sig");
    auto vs = compile("vs_main", "vs_5_0");
    auto ps = compile("ps_main", "ps_5_0");
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd{};
    pd.pRootSignature = root_sig_.Get();
    pd.VS = {vs->GetBufferPointer(), vs->GetBufferSize()};
    pd.PS = {ps->GetBufferPointer(), ps->GetBufferSize()};
    pd.BlendState.RenderTarget[0].RenderTargetWriteMask = 0xF;
    pd.SampleMask = UINT_MAX;
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pd.SampleDesc.Count = 1;
    check_hr(dev->CreateGraphicsPipelineState(&pd, IID_PPV_ARGS(&pso_)), "lighting PSO");
}

void LightingPass::render(Gpu& gpu, ID3D12GraphicsCommandList* cl, GBuffer& gb, const ViewMatrices& vm,
                          const LightingParams& p) {
    if (p.mode == ViewMode::Lit)
        throw std::runtime_error("Approximate lighting was removed; original game inputs are required");
    for (auto& r : gb.rt)
        Gpu::barrier(cl, r.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    Gpu::barrier(cl, gb.depth.Get(), D3D12_RESOURCE_STATE_DEPTH_WRITE, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    Gpu::barrier(cl, gb.lit.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);

    auto cb = gpu.dynamic(sizeof(LightingConstants));
    LightingConstants c{};
    c.eye = vm.eye; c.exposure = p.exposure;
    c.fwd = vm.fwd; c.fx = vm.fx;
    c.right = vm.right; c.fy = vm.fy;
    c.up = vm.up; c.mode = uint32_t(p.mode);
    c.sun_dir = normalize(V3{std::cos(p.sun_azimuth) * std::cos(p.sun_elevation),
                             std::sin(p.sun_azimuth) * std::cos(p.sun_elevation), std::sin(p.sun_elevation)});
    c.sun_intensity = p.sun_intensity;
    c.sun_color = p.sun_color;
    c.sky_intensity = p.sky_intensity;
    c.sky_top = p.sky_top;
    c.sky_horizon = p.sky_horizon;
    c.ground = p.ground;
    c.bg_top = p.background_top;
    c.bg_bottom = p.background_bottom;
    c.inv_w = 1.0f / float(gb.width());
    c.inv_h = 1.0f / float(gb.height());
    std::memcpy(cb.cpu, &c, sizeof(c));

    cl->OMSetRenderTargets(1, &gb.lit_rtv, FALSE, nullptr);
    D3D12_VIEWPORT vp{0, 0, float(gb.width()), float(gb.height()), 0, 1};
    D3D12_RECT sc{0, 0, LONG(gb.width()), LONG(gb.height())};
    cl->RSSetViewports(1, &vp);
    cl->RSSetScissorRects(1, &sc);
    cl->SetPipelineState(pso_.Get());
    cl->SetGraphicsRootSignature(root_sig_.Get());
    ID3D12DescriptorHeap* heaps[] = {gpu.srv().heap()};
    cl->SetDescriptorHeaps(1, heaps);
    cl->SetGraphicsRootConstantBufferView(0, cb.gpu);
    cl->SetGraphicsRootDescriptorTable(1, gpu.srv().gpu(gb.srv_first));
    cl->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    cl->DrawInstanced(3, 1, 0, 0);

    Gpu::barrier(cl, gb.lit.Get(), D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE);
    for (auto& r : gb.rt)
        Gpu::barrier(cl, r.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET);
    Gpu::barrier(cl, gb.depth.Get(), D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE, D3D12_RESOURCE_STATE_DEPTH_WRITE);
}

} // namespace nim
