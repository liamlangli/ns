// Exercise copy footprints and submission failures without relying on a
// particular adapter or deliberately hanging a GPU. Link with the GPU core.
#ifdef NS_WIN
#include "../lib/src/gpu.dx12.c"
#include <assert.h>

static HRESULT close_hr, signal_hr, present_hr, event_hr, removed_hr;
static UINT64 completed;
static int executes, signals, presents, events;

static HRESULT STDMETHODCALLTYPE removed(ID3D12Device *device) {
    return removed_hr;
}

static HRESULT STDMETHODCALLTYPE close_list(ID3D12GraphicsCommandList *list) {
    return close_hr;
}

static void STDMETHODCALLTYPE execute(ID3D12CommandQueue *queue, UINT count, ID3D12CommandList *const *lists) {
    assert(count == 1 && lists[0] == (ID3D12CommandList *)_state.command_list);
    executes++;
}

static HRESULT STDMETHODCALLTYPE signal_fence(ID3D12CommandQueue *queue, ID3D12Fence *fence, UINT64 value) {
    assert(value == _state.fence_value + 1);
    signals++;
    return signal_hr;
}

static UINT64 STDMETHODCALLTYPE fence_completed(ID3D12Fence *fence) {
    return completed;
}

static HRESULT STDMETHODCALLTYPE set_event(ID3D12Fence *fence, UINT64 value, HANDLE event) {
    events++;
    return event_hr;
}

static HRESULT STDMETHODCALLTYPE present(IDXGISwapChain3 *swapchain, UINT interval, UINT flags) {
    presents++;
    return present_hr;
}

static UINT copies;
static const D3D12_RESOURCE_DESC bc7 = {.Width = 8, .Height = 8, .MipLevels = 4, .Format = DXGI_FORMAT_BC7_UNORM};

static ULONG STDMETHODCALLTYPE release_texture(ID3D12Resource *resource) {
    return 0;
}

#ifdef _MSC_VER
static D3D12_RESOURCE_DESC *STDMETHODCALLTYPE get_desc(ID3D12Resource *resource, D3D12_RESOURCE_DESC *desc) {
    *desc = bc7;
    return desc;
}
#else
static D3D12_RESOURCE_DESC STDMETHODCALLTYPE get_desc(ID3D12Resource *resource) {
    return bc7;
}
#endif

static void STDMETHODCALLTYPE footprints(ID3D12Device *device, const D3D12_RESOURCE_DESC *desc, UINT mip,
        UINT count, UINT64 offset, D3D12_PLACED_SUBRESOURCE_FOOTPRINT *out, UINT *rows, UINT64 *bytes, UINT64 *total) {
    assert(desc->Format == DXGI_FORMAT_BC7_UNORM && desc->Width == 8 && desc->Height == 8);
    assert(mip >= 1 && mip < desc->MipLevels && count == 1 && !offset);
    out->Footprint = (D3D12_SUBRESOURCE_FOOTPRINT){desc->Format, 4, 4, 1, 256};
    *rows = 1;
    *bytes = *total = 16;
}

static void STDMETHODCALLTYPE copy_texture(ID3D12GraphicsCommandList *list, const D3D12_TEXTURE_COPY_LOCATION *dst,
        UINT x, UINT y, UINT z, const D3D12_TEXTURE_COPY_LOCATION *src, const D3D12_BOX *box) {
    copies++;
    assert(!x && !y && !z && !box && dst->SubresourceIndex == copies);
    assert(src->PlacedFootprint.Offset == (UINT64)(copies - 1) * 512);
    D3D12_SUBRESOURCE_FOOTPRINT f = src->PlacedFootprint.Footprint;
    assert(f.Format == DXGI_FORMAT_BC7_UNORM && f.Width == 4 && f.Height == 4 && f.Depth == 1 && f.RowPitch == 256);
}

static void STDMETHODCALLTYPE barrier(ID3D12GraphicsCommandList *list, UINT count, const D3D12_RESOURCE_BARRIER *items) {
    assert(count == 1 && items->Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION);
}

static void setup(void) {
    static ID3D12DeviceVtbl device_ops = {.GetDeviceRemovedReason = removed, .GetCopyableFootprints = footprints};
    static ID3D12GraphicsCommandListVtbl list_ops = {
        .Close = close_list, .CopyTextureRegion = copy_texture, .ResourceBarrier = barrier
    };
    static ID3D12CommandQueueVtbl queue_ops = {.ExecuteCommandLists = execute, .Signal = signal_fence};
    static ID3D12FenceVtbl fence_ops = {.GetCompletedValue = fence_completed, .SetEventOnCompletion = set_event};
    static IDXGISwapChain3Vtbl swap_ops = {.Present = present};
    static ID3D12Device device = {&device_ops};
    static ID3D12GraphicsCommandList list = {&list_ops};
    static ID3D12CommandQueue queue = {&queue_ops};
    static ID3D12Fence fence = {&fence_ops};
    static IDXGISwapChain3 swapchain = {&swap_ops};
    memset(&_state, 0, sizeof(_state));
    _state.device = &device;
    _state.command_list = &list;
    _state.queue = &queue;
    _state.fence = &fence;
    _state.swapchain = &swapchain;
    _state.valid = _state.commands_open = _state.swapchain_touched = true;
    gpu_v2_set_backend(&_dx12_v2_ops, GPU_CAP_READBACK, GPU_DX12_STORAGE_SLOT_COUNT);
    close_hr = signal_hr = present_hr = removed_hr = S_OK;
    event_hr = E_OUTOFMEMORY;
    completed = 0;
    executes = signals = presents = events = 0;
}

static void check_texture_lifetime(void) {
    setup();
    ID3D12ResourceVtbl methods = {.GetDesc = get_desc, .Release = release_texture};
    ID3D12Resource image = {&methods}, source = {&methods};
    gpu_dx12_memory memory = {.used = true, .logical = 1040, .upload_resource = &source};
    _state.memory = &memory;
    _state.memory_capacity = 1;
    gpu_dx12_texture *t = &_state.textures[1];
    *t = (gpu_dx12_texture){.used = true, .resource = &image, .width = 8, .height = 8,
                            .layers = 1, .mips = 4, .sample_count = 1, .resource_format = DXGI_FORMAT_BC7_UNORM};
    copies = 0;
    for (int mip = 1; mip <= 3; mip++) {
        assert(dx12_texture_copy_from_buffer(1, mip, 0, 0, (mip - 1) * 512, 0, 0));
    }
    assert(copies == 3);
    _state.valid = false;
    dx12_texture_destroy(1);
    for (int depth = 0; depth <= 1; depth++) {
        u32 capacity = depth ? GPU_DX12_DSV_HEAP_SIZE : GPU_DX12_RTV_HEAP_SIZE;
        for (int i = 0; i < 2; i++) {
            *t = (gpu_dx12_texture){.used = true, .resource = &image, .is_depth = depth};
            assert(dx12_allocate_texture_views(t, capacity));
            assert(!dx12_allocate_texture_views(t, 1));
            dx12_texture_destroy(1);
        }
    }
}

static void check_stopped(void) {
    assert(!_state.valid && _state.failed && !_state.commands_open);
    assert(!gpu_caps() && !gpu_storage_slot_count());
    assert(!gpu_request_default_device() && !dx12_ensure_frame());
    int calls = executes + signals + presents + events;
    gpu_commit();
    gpu_wait_idle();
    assert(calls == executes + signals + presents + events);
    assert(!dx12_texture_create(4, 4, 1, PIXELFORMAT_RGBA8, TEXTURE_USAGE_READ, 1, TEXTURE_2D, "aborted"));
}

int main(void) {
    check_texture_lifetime();
    setup();
    present_hr = DXGI_STATUS_OCCLUDED;
    gpu_commit();
    assert(executes == 1 && signals == 1 && presents == 1);
    assert(_state.valid && _state.frames[0].fence_value == 1 && _state.frame_slot == 1);

    setup();
    close_hr = E_INVALIDARG;
    gpu_commit();
    assert(!executes && !signals && !presents);
    check_stopped();

    setup();
    signal_hr = E_FAIL;
    assert(!dx12_flush_and_wait());
    assert(executes == 1 && signals == 1 && !events && !presents);
    assert(!_state.fence_value && !_state.frames[0].fence_value);
    check_stopped();

    setup();
    present_hr = DXGI_ERROR_DEVICE_REMOVED;
    removed_hr = DXGI_ERROR_DEVICE_HUNG;
    gpu_commit();
    assert(executes == 1 && signals == 1 && presents == 1 && _state.frame_slot == 0);
    check_stopped();

    setup();
    assert(!dx12_wait_for_fence(1) && events == 1);
    check_stopped();

    setup();
    completed = UINT64_MAX;
    removed_hr = DXGI_ERROR_DEVICE_RESET;
    _state.frames[0].fence_value = 9;
    assert(!dx12_wait_for_frame(0) && !events && _state.frames[0].fence_value == 9);
    gpu_dx12_capture capture = {.fence = _state.fence, .last_read = 9};
    assert(!gpu_dx12_capture_idle(&capture));
    check_stopped();

    setup();
    assert(!dx12_check(E_OUTOFMEMORY, "CreateCommittedResource", "optional texture", false));
    assert(_state.valid && gpu_storage_slot_count() > 0);
    removed_hr = DXGI_ERROR_DEVICE_HUNG;
    assert(!dx12_check(E_FAIL, "CreateGraphicsPipelineState", "warehouse", false));
    check_stopped();
    puts("gpu_dx12_failure_test: PASS");
    return 0;
}
#endif
