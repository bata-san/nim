#pragma once
#include "nim/content/tfx.hpp"

#include <d3d12.h>
#include <dxgi1_6.h>
#include <wrl/client.h>

#include <algorithm>
#include <cstdint>
#include <array>
#include <deque>
#include <map>
#include <optional>
#include <string>
#include <vector>

namespace nim {

using Microsoft::WRL::ComPtr;

void check_hr(HRESULT hr, const char* what);  // throws std::runtime_error on failure

// First-fit allocator over one shader-visible CBV/SRV/UAV heap. Everything that binds SRVs
// (scenes, the lighting pass, the UI) shares this heap, since only one can be bound at a time.
class DescriptorAllocator {
public:
    void init(ID3D12Device* device, uint32_t count, D3D12_DESCRIPTOR_HEAP_TYPE type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    uint32_t alloc(uint32_t n);  // throws when the heap is exhausted
    void free(uint32_t first, uint32_t n);
    D3D12_CPU_DESCRIPTOR_HANDLE cpu(uint32_t i) const { return {cpu_.ptr + size_t(i) * inc_}; }
    D3D12_GPU_DESCRIPTOR_HANDLE gpu(uint32_t i) const { return {gpu_.ptr + uint64_t(i) * inc_}; }
    ID3D12DescriptorHeap* heap() const { return heap_.Get(); }

private:
    struct Range { uint32_t first, count; };
    ComPtr<ID3D12DescriptorHeap> heap_;
    std::vector<Range> free_;
    D3D12_CPU_DESCRIPTOR_HANDLE cpu_{};
    D3D12_GPU_DESCRIPTOR_HANDLE gpu_{};
    uint32_t inc_ = 0;
};

// Per-frame constant data, from a persistently mapped upload buffer split into frame regions.
struct DynamicAlloc { void* cpu; D3D12_GPU_VIRTUAL_ADDRESS gpu; };

// A range of a shared default-heap buffer (BufferArena). Holding it keeps its chunk alive.
struct GpuBuffer {
    ComPtr<ID3D12Resource> resource;
    uint64_t offset = 0, size = 0;
    D3D12_GPU_VIRTUAL_ADDRESS gpu = 0;
    explicit operator bool() const { return resource != nullptr; }
};
class Gpu;
// Sub-allocates read-only GPU buffers (geometry, constants) from 64 MB default-heap chunks: one
// committed resource per buffer costs a kernel call and 64 KB alignment each, which dominated
// map loading. Chunks stay in COMMON and are promoted implicitly (copy, then vertex / index / SRV
// / CBV reads). Contents are copied on the immediate list: valid after Gpu::flush().
class BufferArena {
public:
    GpuBuffer upload(Gpu& gpu, const void* data, size_t size, size_t align = 256);
    void reset() { chunk_.Reset(); used_ = capacity_ = 0; }

private:
    ComPtr<ID3D12Resource> chunk_;
    uint64_t used_ = 0, capacity_ = 0;
};

class Gpu {
public:
    static constexpr uint32_t kFramesInFlight = 2;

    Gpu() = default;
    Gpu(const Gpu&) = delete;
    Gpu& operator=(const Gpu&) = delete;
    ~Gpu();
    using QueueDeviceHook = ComPtr<ID3D12Device>(*)(ID3D12Device*);
    void init(bool warp = false, QueueDeviceHook queue_hook = nullptr, bool log_device_removal = false);
    // Independent command queue and descriptors on the viewport's device.
    void init_preview(ID3D12Device* device);
    ID3D12Device* device() const { return device_.Get(); }
    ID3D12CommandQueue* queue() const { return queue_.Get(); }
    IDXGIFactory6* factory() const { return factory_.Get(); }
    const std::string& adapter_name() const { return adapter_; }
    uint64_t vram_usage() const;   // bytes of local video memory this process uses
    uint64_t vram_budget() const;
    DescriptorAllocator& srv() { return srv_; }
    ID3D12DescriptorHeap* sampler_heap() const { return samplers_.heap(); }
    uint32_t sampler(const D3D12_SAMPLER_DESC& desc);

    // Command list for uploads and headless work; flush() submits it and waits for the GPU.
    ID3D12GraphicsCommandList* immediate() { return list_.Get(); }
    void flush();
    // Submits the immediate list without waiting (uploads that later work on the same queue
    // reads) and opens a fresh one; staging is recycled when the GPU is done with it.
    void submit();
    uint64_t signal();               // signals the queue fence, returns the value
    void wait(uint64_t fence_value); // blocks until the fence reaches it
    void wait_idle() { wait(signal()); }
    // Work recorded now completes by fence value pending_fence(): any later signal covers it once
    // the list holding it was submitted. completed() is the value the GPU has reached.
    uint64_t pending_fence() const { return fence_value_ + 1; }
    uint64_t completed() const { return fence_->GetCompletedValue(); }
    // begin_frame() counts epochs. Work recorded in an earlier epoch is done once epoch_done()
    // (pending_fence() is not enough for a list still open: a mid-frame flush() signals past it
    // before that list is submitted).
    uint64_t epoch() const { return epoch_; }
    bool epoch_done(uint64_t e) const {
        if (e >= epoch_) return false;
        if (epoch_ - e > epoch_end_fences_.size()) return true;  // the viewer waits two frames back
        return completed() >= epoch_end_fences_[e % epoch_end_fences_.size()];
    }
    // Throws when the device was removed (a GPU fault); with NIM_D3D_DEBUG=1 logs DRED first.
    void check_device();
    bool removed() const { return removed_; }

    void begin_frame(uint32_t frame_index);  // recycles that frame's dynamic region
    DynamicAlloc dynamic(size_t size);       // 256-byte aligned, valid for the current frame
    // `n` consecutive shader-visible descriptors (srv() indices), valid for the current frame:
    // per-draw tables, so draws recorded into one list never overwrite each other's views.
    uint32_t transient_descriptors(uint32_t n);
    // Immutable view tables can be shared by draws with identical resolved resources/views.
    // Entries belong to a fence-protected frame region, never an in-flight mutable table.
    std::optional<uint32_t> find_transient_table(std::span<const uint64_t> key);
    void cache_transient_table(std::vector<uint64_t> key, uint32_t first, std::span<ID3D12Resource* const> resources);
    size_t transient_table_hits() const { return table_hits_; }
    size_t transient_table_count() const { return table_cache_[table_frame_].size(); }
    // This frame's use of the per-frame regions (descriptors, upload bytes).
    uint32_t transient_used() const { return transient_offset_ - (transient_end_ - transient_per_frame_); }
    size_t dynamic_used() const { return dynamic_offset_ - (dynamic_end_ - dynamic_per_frame_); }
    // Work recorded on the immediate list only and flushed can hand its descriptors back.
    uint32_t transient_mark() const { return transient_offset_; }
    void transient_rewind(uint32_t mark);
    // The same for this frame's upload region (only after flushing the immediate work that read it).
    size_t dynamic_mark() const { return dynamic_offset_; }
    void dynamic_rewind(size_t mark) { dynamic_offset_ = mark; }

    ComPtr<ID3D12Resource> buffer(size_t size, D3D12_HEAP_TYPE heap, D3D12_RESOURCE_STATES state,
                                  D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE);
    ComPtr<ID3D12Resource> upload(const void* data, size_t size);  // upload-heap buffer with contents
    // Records a copy of `data` into dst at dst_offset on the immediate list (staged in a shared
    // upload ring that is recycled by flush()).
    void stage_copy(ID3D12Resource* dst, uint64_t dst_offset, const void* data, size_t size);
    // volume=true preserves the original Texture3D shader contract even with a single Z slice.
    ComPtr<ID3D12Resource> texture(const Texture& t, bool volume = false);  // records the copy on the immediate list
    ComPtr<ID3D12Resource> texture2d(uint32_t w, uint32_t h, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags,
                                     D3D12_RESOURCE_STATES state, const D3D12_CLEAR_VALUE* clear);
    // Copies a 2D texture back to the CPU (tightly packed rows). Flushes.
    std::vector<uint8_t> read_texture(ID3D12Resource* tex, D3D12_RESOURCE_STATES state, uint32_t bytes_per_pixel, uint32_t subresource = 0);

    static void barrier(ID3D12GraphicsCommandList* cl, ID3D12Resource* r, D3D12_RESOURCE_STATES from,
                        D3D12_RESOURCE_STATES to);

private:
    void init_queue(uint32_t descriptors, ID3D12Device* queue_device = nullptr);
    ComPtr<IDXGIFactory6> factory_;
    ComPtr<IDXGIAdapter3> adapter3_;
    ComPtr<ID3D12Device> device_;
    ComPtr<ID3D12CommandQueue> queue_;
    ComPtr<ID3D12CommandAllocator> alloc_;
    ComPtr<ID3D12GraphicsCommandList> list_;
    ComPtr<ID3D12Fence> fence_;
    uint64_t fence_value_ = 0;
    uint64_t epoch_ = 0;
    std::array<uint64_t, 8> epoch_end_fences_{};
    bool removed_ = false;
    HANDLE event_ = nullptr;
    std::vector<ComPtr<ID3D12Resource>> keep_;  // staging kept alive until the next flush
    ComPtr<ID3D12Resource> staging_;
    uint8_t* staging_cpu_ = nullptr;
    size_t staging_used_ = 0;
    // submit(): immediate lists on the GPU without a wait; their allocators, staging chunks and
    // kept resources are recycled once their fence completes.
    struct StagingChunk { ComPtr<ID3D12Resource> resource; uint8_t* cpu = nullptr; };
    struct InFlight {
        uint64_t fence = 0;
        ComPtr<ID3D12CommandAllocator> alloc;
        std::vector<ComPtr<ID3D12Resource>> keep;
        std::vector<StagingChunk> staging;
    };
    std::vector<StagingChunk> staging_full_;  // chunks this open list's copies read
    std::vector<StagingChunk> staging_free_;
    std::vector<ComPtr<ID3D12CommandAllocator>> alloc_free_;
    std::deque<InFlight> in_flight_;
    void reclaim();
    static constexpr size_t kStagingChunk = 32 << 20;
    DescriptorAllocator srv_, samplers_;
    std::vector<std::pair<D3D12_SAMPLER_DESC, uint32_t>> sampler_descriptors_;
    ComPtr<ID3D12Resource> dynamic_;
    uint8_t* dynamic_cpu_ = nullptr;
    size_t dynamic_offset_ = 0, dynamic_end_ = 0;
    uint32_t transient_first_ = 0, transient_offset_ = 0, transient_end_ = 0;
    struct CachedTable { uint32_t first; std::vector<ComPtr<ID3D12Resource>> resources; };
    struct TableKeyLess {
        using is_transparent = void;
        bool operator()(std::span<const uint64_t> a, std::span<const uint64_t> b) const {
            return std::lexicographical_compare(a.begin(), a.end(), b.begin(), b.end());
        }
    };
    std::array<std::map<std::vector<uint64_t>, CachedTable, TableKeyLess>, kFramesInFlight> table_cache_;
    uint32_t table_frame_ = 0;
    size_t table_hits_ = 0;
    uint32_t transient_per_frame_ = 1 << 17;  // a map frame with ~1300 lights uses ~16k
    std::string adapter_;
    size_t dynamic_per_frame_ = 128 << 20;  // ~12 MB for the same frame
};

} // namespace nim
