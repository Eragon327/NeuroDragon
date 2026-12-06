// L0 harness for fg/MotionSanitize.cpp under the D3D12 debug layer + GPU-based validation.
// Build: tests/fg_sanitize/build.bat. Exit code 0 = no debug-layer message of severity
// ERROR/CORRUPTION, device not removed, and the output/counter match the expectation.
#define NOMINMAX
#include "../../src/neurodragon/fg/MotionSanitize.cpp"

#include <dxgi1_4.h>
#include <wrl/client.h>
#include <d3d12sdklayers.h>
#include <cmath>
#include <cstdio>
#include <vector>

#pragma comment(lib, "d3d12.lib")
#pragma comment(lib, "dxgi.lib")

using Microsoft::WRL::ComPtr;
namespace s = neurodragon::fg::sanitize;

static std::uint16_t toHalf(float f) {
    if (std::isnan(f)) return 0x7e00;
    std::uint32_t x;
    std::memcpy(&x, &f, 4);
    std::uint32_t sign = (x >> 16) & 0x8000, e = ((x >> 23) & 0xff), m = x & 0x7fffff;
    int exp = int(e) - 127 + 15;
    if (exp >= 31) return std::uint16_t(sign | 0x7c00);
    if (exp <= 0) return std::uint16_t(sign);
    return std::uint16_t(sign | (exp << 10) | (m >> 13));
}
static float fromHalf(std::uint16_t h) {
    std::uint32_t e = (h >> 10) & 31, m = h & 1023;
    float v = e == 0 ? std::ldexp(float(m), -24) : std::ldexp(float(m | 1024), int(e) - 25);
    return (h & 0x8000) ? -v : v;
}

int main() {
    ComPtr<ID3D12Debug> debug;
    if (SUCCEEDED(D3D12GetDebugInterface(IID_PPV_ARGS(&debug)))) {
        debug->EnableDebugLayer();
        ComPtr<ID3D12Debug1> d1;
        if (SUCCEEDED(debug.As(&d1))) d1->SetEnableGPUBasedValidation(TRUE);
    } else {
        std::printf("FAIL no debug layer\n");
        return 2;
    }
    ComPtr<ID3D12Device> device;
    if (FAILED(D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_12_0, IID_PPV_ARGS(&device)))) return 3;
    ComPtr<ID3D12InfoQueue> info;
    device.As(&info);
    D3D12_COMMAND_QUEUE_DESC qd{};
    qd.Type = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ComPtr<ID3D12CommandQueue> queue;
    device->CreateCommandQueue(&qd, IID_PPV_ARGS(&queue));
    ComPtr<ID3D12Fence> fence;
    device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    UINT64 fenceValue = 0;

    unsigned const W = 1920, H = 1080;
    auto texture = [&](DXGI_FORMAT fmt) {
        D3D12_RESOURCE_DESC d{};
        d.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
        d.Width = W; d.Height = H; d.DepthOrArraySize = d.MipLevels = 1; d.Format = fmt; d.SampleDesc.Count = 1;
        D3D12_HEAP_PROPERTIES hp{}; hp.Type = D3D12_HEAP_TYPE_DEFAULT;
        ComPtr<ID3D12Resource> r;
        device->CreateCommittedResource(&hp, D3D12_HEAP_FLAG_NONE, &d, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&r));
        return r;
    };
    auto motion = texture(DXGI_FORMAT_R16G16_FLOAT);
    auto depth  = texture(DXGI_FORMAT_R32_FLOAT);
    // The camera pans 300 px per frame (see `pan` below), so a static point has mv = (300, 0).
    //   everywhere          (300, 0)     large but exactly the camera motion      -> kept
    //   block A 200x100     (3000, 1500) the cart's kind of vector                -> zeroed
    //   block B 100x100     (360, 0)     an object moving 60 px against the world -> kept
    //   block C 100x100     (20, 0)      nearly camera-attached, like the hand    -> kept
    //   block D 100x100     (-100, 0)    400 px from the camera motion            -> zeroed
    //   10 pixels           NaN                                                   -> zeroed
    std::vector<std::uint16_t> mv(W * H * 2);
    std::vector<float>         z(W * H, 0.99f);
    unsigned expectBad = 0;
    for (unsigned y = 0; y < H; ++y)
        for (unsigned x = 0; x < W; ++x) {
            float vx = 300.0f, vy = 0.0f;
            if (x >= 800 && x < 1000 && y >= 900 && y < 1000) { vx = 3000.0f; vy = 1500.0f; ++expectBad; }
            if (x >= 100 && x < 200 && y >= 300 && y < 400) vx = 360.0f;
            if (x >= 300 && x < 400 && y >= 300 && y < 400) vx = 20.0f;
            if (x >= 500 && x < 600 && y >= 300 && y < 400) { vx = -100.0f; ++expectBad; }
            if (y == 10 && x < 10) { vx = NAN; ++expectBad; }
            mv[(y * W + x) * 2] = toHalf(vx);
            mv[(y * W + x) * 2 + 1] = toHalf(vy);
        }
    // Upload both via an upload buffer.
    auto upload = [&](ID3D12Resource* dst, void const* data, unsigned bpp, ComPtr<ID3D12GraphicsCommandList>& list,
                      std::vector<ComPtr<ID3D12Resource>>& keep) {
        D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{}; UINT rows; UINT64 rowBytes, total;
        auto desc = dst->GetDesc();
        device->GetCopyableFootprints(&desc, 0, 1, 0, &fp, &rows, &rowBytes, &total);
        auto up = s::buffer(device.Get(), D3D12_HEAP_TYPE_UPLOAD, total, D3D12_RESOURCE_STATE_GENERIC_READ, D3D12_RESOURCE_FLAG_NONE);
        void* p; up->Map(0, nullptr, &p);
        for (UINT r = 0; r < rows; ++r) std::memcpy(static_cast<char*>(p) + r * fp.Footprint.RowPitch, static_cast<char const*>(data) + size_t(r) * W * bpp, W * bpp);
        up->Unmap(0, nullptr);
        D3D12_TEXTURE_COPY_LOCATION s0{}, d0{};
        s0.pResource = up; s0.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; s0.PlacedFootprint = fp;
        d0.pResource = dst; d0.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
        list->CopyTextureRegion(&d0, 0, 0, 0, &s0, nullptr);
        D3D12_RESOURCE_BARRIER b{}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.pResource = dst;
        b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST; b.Transition.StateAfter = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
        list->ResourceBarrier(1, &b);
        keep.emplace_back(up);
        up->Release();
    };
    ComPtr<ID3D12CommandAllocator> alloc;
    device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc));
    ComPtr<ID3D12GraphicsCommandList> list;
    device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc.Get(), nullptr, IID_PPV_ARGS(&list));
    std::vector<ComPtr<ID3D12Resource>> keep;
    upload(motion.Get(), mv.data(), 4, list, keep);
    upload(depth.Get(), z.data(), 4, list, keep);
    list->Close();
    ID3D12CommandList* l0[] = {list.Get()};
    queue->ExecuteCommandLists(1, l0);
    auto wait = [&] {
        queue->Signal(fence.Get(), ++fenceValue);
        HANDLE e = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        fence->SetEventOnCompletion(fenceValue, e);
        WaitForSingleObject(e, 10000);
        CloseHandle(e);
    };
    wait();

    // Row vectors: clip' = clip * M shifts NDC x by 0.3125 = 300 px at W = 1920.
    float pan[16] = {1,0,0,0, 0,1,0,0, 0,0,1,0, 300.0f * 2.0f / W,0,0,1};
    // EXP-0251 made the pass opt-in, so a harness that never enables it would read the
    // untouched input back and "fail" forever. Enable it for this run.
    s::setEnabled(true);
    void* out = nullptr;
    for (unsigned frame = 0; frame < 7; ++frame) {
        alloc->Reset();
        list->Reset(alloc.Get(), nullptr);
        float const* m = frame == 3 ? nullptr : pan;           // one frame without a matrix
        out = s::record(list.Get(), motion.Get(), depth.Get(), m, W, H, frame);
        list->Close();
        queue->ExecuteCommandLists(1, l0);
        wait();
    }
    // Read the output back.
    ComPtr<ID3D12Resource> rb;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT fp{}; UINT rows; UINT64 rowBytes, total;
    auto od = static_cast<ID3D12Resource*>(out)->GetDesc();
    device->GetCopyableFootprints(&od, 0, 1, 0, &fp, &rows, &rowBytes, &total);
    rb.Attach(s::buffer(device.Get(), D3D12_HEAP_TYPE_READBACK, total, D3D12_RESOURCE_STATE_COPY_DEST, D3D12_RESOURCE_FLAG_NONE));
    alloc->Reset();
    list->Reset(alloc.Get(), nullptr);
    D3D12_RESOURCE_BARRIER b{}; b.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION; b.Transition.pResource = static_cast<ID3D12Resource*>(out);
    b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE; b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    list->ResourceBarrier(1, &b);
    D3D12_TEXTURE_COPY_LOCATION src{}, dst{};
    src.pResource = static_cast<ID3D12Resource*>(out); src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    dst.pResource = rb.Get(); dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT; dst.PlacedFootprint = fp;
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);
    std::swap(b.Transition.StateBefore, b.Transition.StateAfter);
    list->ResourceBarrier(1, &b);
    list->Close();
    queue->ExecuteCommandLists(1, l0);
    wait();
    void* p; rb->Map(0, nullptr, &p);
    unsigned zeroed = 0, kept = 0, wrong = 0;
    for (unsigned y = 0; y < H; ++y)
        for (unsigned x = 0; x < W; ++x) {
            auto const* px = reinterpret_cast<std::uint16_t const*>(static_cast<char const*>(p) + y * fp.Footprint.RowPitch) + x * 2;
            float ox = fromHalf(px[0]), oy = fromHalf(px[1]);
            bool bad = (x >= 800 && x < 1000 && y >= 900 && y < 1000) || (y == 10 && x < 10)
                    || (x >= 500 && x < 600 && y >= 300 && y < 400);
            float want = 300.0f;
            if (x >= 100 && x < 200 && y >= 300 && y < 400) want = 360.0f;
            if (x >= 300 && x < 400 && y >= 300 && y < 400) want = 20.0f;
            if (bad) { if (ox == 0 && oy == 0) ++zeroed; else ++wrong; }
            else { if (ox == want && oy == 0) ++kept; else ++wrong; }
        }
    rb->Unmap(0, nullptr);
    std::uint32_t const counter = s::gCounts ? s::gCounts[(6 % 3) * (s::kCell / 4)] : 0xffffffff;
    HRESULT const removed = device->GetDeviceRemovedReason();
    UINT64 bad = 0;
    if (info) {
        for (UINT64 i = 0, n = info->GetNumStoredMessages(); i < n; ++i) {
            SIZE_T len = 0;
            info->GetMessage(i, nullptr, &len);
            std::vector<char> buf(len);
            auto* msg = reinterpret_cast<D3D12_MESSAGE*>(buf.data());
            info->GetMessage(i, msg, &len);
            if (msg->Severity <= D3D12_MESSAGE_SEVERITY_ERROR) { ++bad; std::printf("D3D12 %d: %s\n", msg->Severity, msg->pDescription); }
        }
    }
    std::printf("expectBad=%u zeroed=%u kept=%u wrong=%u counter(frame6)=%u removed=0x%08x debugErrors=%llu loggerErrors=%d\n",
                expectBad, zeroed, kept, wrong, counter, unsigned(removed), bad, neurodragon::utils::logger().errors);
    bool const ok = removed == S_OK && bad == 0 && wrong == 0 && zeroed == expectBad && counter == expectBad
                 && neurodragon::utils::logger().errors == 0;
    std::printf(ok ? "PASS\n" : "FAIL\n");
    s::release();
    return ok ? 0 : 1;
}
