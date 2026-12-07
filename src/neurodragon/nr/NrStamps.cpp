#include "neurodragon/nr/NrStamps.h"

#include "neurodragon/Test.h"
#include "neurodragon/nr/NrLog.h"

#include <algorithm>
#include <cstdint>
#include <string>
#include <vector>

namespace neurodragon::nr {

// Timestamps: kSlots distinct frame slots, six brackets per slot (docs/L 1.7):
//   0 = our whole NR evaluation   1 = the engine's own DLSS
//   2 = the HDR->LDR encode       3 = the network evaluate
//   4 = the composite pass        5 = RCAS sharpening (src/neurodragon/sr)
// A pair is harvested kHarvestDelay frames later, because nothing in this process
// can signal a fence on the game's queue.
constexpr int           kStampSlots   = 8;
constexpr int           kStampPerSlot = kStampKinds * 2;
constexpr std::uint64_t kHarvestDelay = 3;

struct StampRing {
    ID3D12QueryHeap*    heap      = nullptr;
    ID3D12Resource*     readback  = nullptr;
    std::uint64_t*      mapped    = nullptr;
    std::uint64_t       frequency = 0;
    std::uint64_t       frameOf[kStampSlots]{};
    unsigned            pending[kStampSlots]{};
    bool                active = false;
    std::vector<double> samples[kStampKinds];
    unsigned            dropped[kStampKinds]{};
    unsigned            recorded[kStampKinds]{};
};

StampRing gStamps;

// The panel reads these; the render thread publishes them a few times per second
// (publishMedian), so a reader can never see a half-appended sample vector.
std::atomic<double>   gStampMedianMs[kStampKinds]{};
std::atomic<unsigned> gStampMedianCount[kStampKinds]{};

void publishMedian(int id) {
    if (id < 0 || id >= kStampKinds) return;
    auto const& values = gStamps.samples[id];
    if (values.empty()) return;

    std::vector<double> sorted = values;
    std::sort(sorted.begin(), sorted.end());
    gStampMedianMs[id].store(sorted[sorted.size() / 2], std::memory_order_relaxed);
    gStampMedianCount[id].store(static_cast<unsigned>(sorted.size()), std::memory_order_relaxed);
}

bool ensureStamps(ID3D12Device* device) {
    if (gStamps.active) {
        return true;
    }
    D3D12_QUERY_HEAP_DESC query{};
    query.Type  = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    query.Count = static_cast<UINT>(kStampSlots * kStampPerSlot);
    if (FAILED(device->CreateQueryHeap(&query, IID_PPV_ARGS(&gStamps.heap)))) {
        NR_DEBUG("[nr] timestamp heap 创建失败，计时关闭");
        return false;
    }
    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;
    D3D12_RESOURCE_DESC buffer{};
    buffer.Dimension        = D3D12_RESOURCE_DIMENSION_BUFFER;
    buffer.Width            = sizeof(std::uint64_t) * kStampSlots * kStampPerSlot;
    buffer.Height           = 1;
    buffer.DepthOrArraySize = 1;
    buffer.MipLevels        = 1;
    buffer.SampleDesc       = {1, 0};
    buffer.Layout           = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    if (FAILED(device->CreateCommittedResource(
            &heap,
            D3D12_HEAP_FLAG_NONE,
            &buffer,
            D3D12_RESOURCE_STATE_COPY_DEST,
            nullptr,
            IID_PPV_ARGS(&gStamps.readback)
        ))) {
        NR_DEBUG("[nr] timestamp readback 分配失败，计时关闭");
        return false;
    }
    D3D12_RANGE readRange{0, static_cast<SIZE_T>(buffer.Width)};
    if (FAILED(gStamps.readback->Map(0, &readRange, reinterpret_cast<void**>(&gStamps.mapped))) || !gStamps.mapped) {
        NR_DEBUG("[nr] timestamp readback map 失败，计时关闭");
        return false;
    }
    D3D12_COMMAND_QUEUE_DESC queueDesc{};
    queueDesc.Type            = D3D12_COMMAND_LIST_TYPE_DIRECT;
    ID3D12CommandQueue* queue = nullptr;
    if (SUCCEEDED(device->CreateCommandQueue(&queueDesc, IID_PPV_ARGS(&queue))) && queue) {
        queue->GetTimestampFrequency(&gStamps.frequency);
        queue->Release();
    }
    if (!gStamps.frequency) {
        NR_DEBUG("[nr] 取不到 timestamp frequency，计时关闭");
        return false;
    }
    gStamps.active = true;
    NR_DEBUG("[nr] timestamp 频率 %llu", static_cast<unsigned long long>(gStamps.frequency));
    return true;
}

void reportOne(int id, [[maybe_unused]] char const* name) {
    auto const& values = gStamps.samples[id];
    if (values.empty()) {
        NR_DEBUG("[nr] gpu %s: 没有可用样本 (recorded=%u dropped=%u)", name, gStamps.recorded[id], gStamps.dropped[id]);
        return;
    }
    publishMedian(id);
#ifdef TEST
    std::vector<double> sorted = values;
    std::sort(sorted.begin(), sorted.end());
    double sum = 0.0;
    for (double const v : sorted) {
        sum += v;
    }
    double const median = sorted[sorted.size() / 2];
    NR_DEBUG(
        "[nr] gpu %s ms median=%.3f mean=%.3f min=%.3f max=%.3f n=%zu dropped=%u",
        name,
        median,
        sum / static_cast<double>(sorted.size()),
        sorted.front(),
        sorted.back(),
        sorted.size(),
        gStamps.dropped[id]
    );
#endif
}

void nrEnsureStamps(void* commandList) {
    if (gStamps.active || !commandList) {
        return;
    }
    auto*         cmd    = static_cast<ID3D12GraphicsCommandList*>(commandList);
    ID3D12Device* device = nullptr;
    if (FAILED(cmd->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&device))) || !device) {
        return;
    }
    ensureStamps(device);
    device->Release();
}

void nrStampBegin(void* commandList, std::uint64_t frame, int id) {
    if (!gStamps.active || !commandList || id < 0 || id >= kStampKinds) {
        return;
    }
    auto*     cmd   = static_cast<ID3D12GraphicsCommandList*>(commandList);
    int const slot  = static_cast<int>(frame % kStampSlots);
    int const index = slot * kStampPerSlot + id * 2;
    cmd->EndQuery(gStamps.heap, D3D12_QUERY_TYPE_TIMESTAMP, static_cast<UINT>(index));
}

void nrStampEnd(void* commandList, std::uint64_t frame, int id) {
    if (!gStamps.active || !commandList || id < 0 || id >= kStampKinds) {
        return;
    }
    auto*     cmd   = static_cast<ID3D12GraphicsCommandList*>(commandList);
    int const slot  = static_cast<int>(frame % kStampSlots);
    int const index = slot * kStampPerSlot + id * 2;
    cmd->EndQuery(gStamps.heap, D3D12_QUERY_TYPE_TIMESTAMP, static_cast<UINT>(index + 1));
    cmd->ResolveQueryData(
        gStamps.heap,
        D3D12_QUERY_TYPE_TIMESTAMP,
        static_cast<UINT>(index),
        2,
        gStamps.readback,
        static_cast<UINT64>(index) * sizeof(std::uint64_t)
    );
    gStamps.pending[slot] |= 1u << static_cast<unsigned>(id);
    gStamps.frameOf[slot]  = frame;
    ++gStamps.recorded[id];
}

void nrStampTick(std::uint64_t frame) {
    if (!gStamps.active || !gStamps.mapped) {
        return;
    }
    for (int slot = 0; slot < kStampSlots; ++slot) {
        if (!gStamps.pending[slot]) {
            continue;
        }
        if (frame < gStamps.frameOf[slot] + kHarvestDelay) {
            continue;
        }
        for (int id = 0; id < kStampKinds; ++id) {
            if ((gStamps.pending[slot] & (1u << static_cast<unsigned>(id))) == 0) {
                continue;
            }
            int const           index = slot * kStampPerSlot + id * 2;
            std::uint64_t const begin = gStamps.mapped[index];
            std::uint64_t const end   = gStamps.mapped[index + 1];
            bool                valid = end > begin && begin != 0 && end != 0;
            double              ms    = 0.0;
            if (valid) {
                ms = static_cast<double>(end - begin) * 1000.0 / static_cast<double>(gStamps.frequency);
                // A frame pair never legitimately exceeds a fifth of a second,
                // and never finishes in under 20 microseconds.
                valid = ms > 0.02 && ms < 200.0;
            }
            if (valid) {
                gStamps.samples[id].push_back(ms);
                // Rolling window: in Replace mode the panel wants live numbers, so
                // the vectors are no longer drained at every window boundary.
                constexpr size_t kMaxSamples = 240;
                if (gStamps.samples[id].size() > kMaxSamples) {
                    gStamps.samples[id].erase(gStamps.samples[id].begin());
                }
            } else {
                ++gStamps.dropped[id];
            }
        }
        gStamps.pending[slot] = 0;
    }

    // Publish a few times per second rather than once per measurement window, so
    // the panel's GPU row tracks the picture instead of a number from 30 s ago.
    if (frame % 30 == 0) {
        for (int id = 0; id < kStampKinds; ++id) {
            publishMedian(id);
        }
    }
}

void nrStampReport() {
    if (!gStamps.active) {
        return;
    }
    reportOne(0, "nr");
    reportOne(1, "engine-dlss");
    reportOne(2, "encode");
    reportOne(3, "evaluate");
    reportOne(4, "composite");
    reportOne(5, "rcas");
}

void nrStampReset() {
    // Only the raw samples: the published medians are what the panel shows between
    // windows, and clearing them here used to blank the panel right after every
    // measurement window ended.
    for (int id = 0; id < kStampKinds; ++id) {
        gStamps.samples[id].clear();
        gStamps.dropped[id]  = 0;
        gStamps.recorded[id] = 0;
    }
}

void nrStampClearReported() {
    for (int id = 0; id < kStampKinds; ++id) {
        gStampMedianMs[id].store(0.0, std::memory_order_relaxed);
        gStampMedianCount[id].store(0, std::memory_order_relaxed);
    }
}


bool stampsActive() { return gStamps.active; }

} // namespace neurodragon::nr
