#include "neurodragon/nr/D3D12Bridge.h"
#include "neurodragon/nr/NrLog.h"

#include "neurodragon/Test.h"

#include <Windows.h>

#include <d3d12.h>
#include <wrl/client.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>

// TEST-build colour dumps: the readback staging buffers, the BMP writer and the
// four-slot capture ring live here so the NR bridge only carries the call sites.
namespace neurodragon::nr {

namespace {

#ifdef TEST
struct ColorDump {
    Microsoft::WRL::ComPtr<ID3D12Resource> staging;
    bool                                   recorded = false;
    std::uint32_t                          width    = 0;
    std::uint32_t                          height   = 0;
    std::uint32_t                          rowPitch = 0;
    std::string                            fileName;
    int                                    domain = 0; // 0 linear HDR, 1 encoded, 2 linear LDR
};

ColorDump  gDumps[4]; // up to four resources captured on the SAME frame
ColorDump* gDumpTarget = &gDumps[0];

float halfToFloat(std::uint16_t h) {
    std::uint32_t const sign = (h & 0x8000u) << 16;
    std::uint32_t const exp  = (h >> 10) & 0x1Fu;
    std::uint32_t       mant = h & 0x3FFu;
    std::uint32_t       bits = 0;
    if (exp == 0) {
        if (mant == 0) {
            bits = sign;
        } else {
            int shift = 0;
            while ((mant & 0x400u) == 0) {
                mant <<= 1;
                ++shift;
            }
            mant &= 0x3FFu;
            bits  = sign | ((127 - 15 - shift) << 23) | (mant << 13);
        }
    } else if (exp == 31) {
        bits = sign | 0x7F800000u | (mant << 13);
    } else {
        bits = sign | ((exp + 127 - 15) << 23) | (mant << 13);
    }
    float out = 0;
    std::memcpy(&out, &bits, sizeof(out));
    return out;
}

std::uint8_t toSrgb8(float v) {
    if (!(v > 0)) {
        return 0;
    }
    if (v > 1) {
        v = 1;
    }
    float const s = std::pow(v, 1.0f / 2.2f) * 255.0f;
    return static_cast<std::uint8_t>(s);
}
#endif

} // namespace

namespace {

#ifdef TEST
// Directory of this mod's DLL, supplied by nrSetModDirectory() (LeviLamina's
// Mod::getModDir). Declared up here because the dump writer needs it before the
// NGX section below.
std::wstring gModDirectory;

std::wstring moduleDirectory() { return gModDirectory; }

// Dumps are diagnostics, not deliverables: <mod>/dump/<name>. Returns an empty
// path when the mod directory is unknown, which simply skips the dump.
std::wstring dumpFilePath(std::string const& name) {
    auto dir = std::filesystem::path(moduleDirectory());
    if (dir.empty()) {
        return {};
    }
    dir /= L"dump";
    std::error_code error;
    std::filesystem::create_directories(dir, error);
    dir /= name;
    return dir.wstring();
}

void queueDump(void* commandList, void* resource, char const* fileName, int domain) {
    if (gDumpTarget->recorded || !commandList || !resource) {
        return;
    }
    auto*                     res  = static_cast<ID3D12Resource*>(resource);
    auto*                     cmd  = static_cast<ID3D12GraphicsCommandList*>(commandList);
    D3D12_RESOURCE_DESC const desc = res->GetDesc();

    ID3D12Device* device = nullptr;
    if (FAILED(res->GetDevice(__uuidof(ID3D12Device), reinterpret_cast<void**>(&device))) || !device) {
        return;
    }

    std::uint32_t rowPitch = static_cast<std::uint32_t>(desc.Width) * 8u; // RGBA16F
    rowPitch               = (rowPitch + 255u) & ~255u;

    D3D12_RESOURCE_DESC bufferDesc{};
    bufferDesc.Dimension        = D3D12_RESOURCE_DIMENSION_BUFFER;
    bufferDesc.Width            = static_cast<UINT64>(rowPitch) * desc.Height;
    bufferDesc.Height           = 1;
    bufferDesc.DepthOrArraySize = 1;
    bufferDesc.MipLevels        = 1;
    bufferDesc.Format           = DXGI_FORMAT_UNKNOWN;
    bufferDesc.SampleDesc       = {1, 0};
    bufferDesc.Layout           = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;

    D3D12_HEAP_PROPERTIES heap{};
    heap.Type = D3D12_HEAP_TYPE_READBACK;

    if (FAILED(device->CreateCommittedResource(
            &heap,
            D3D12_HEAP_FLAG_NONE,
            &bufferDesc,
            D3D12_RESOURCE_STATE_COPY_DEST,
            nullptr,
            IID_PPV_ARGS(&gDumpTarget->staging)
        ))) {
        device->Release();
        return;
    }
    device->Release();

    D3D12_RESOURCE_BARRIER barrier{};
    barrier.Type                   = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource   = res;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
    barrier.Transition.StateAfter  = D3D12_RESOURCE_STATE_COPY_SOURCE;
    cmd->ResourceBarrier(1, &barrier);

    D3D12_TEXTURE_COPY_LOCATION src{};
    src.pResource        = res;
    src.Type             = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;

    D3D12_TEXTURE_COPY_LOCATION dst{};
    dst.pResource                          = gDumpTarget->staging.Get();
    dst.Type                               = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint.Footprint.Format   = desc.Format;
    dst.PlacedFootprint.Footprint.Width    = static_cast<UINT>(desc.Width);
    dst.PlacedFootprint.Footprint.Height   = desc.Height;
    dst.PlacedFootprint.Footprint.Depth    = 1;
    dst.PlacedFootprint.Footprint.RowPitch = rowPitch;
    cmd->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr);

    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_SOURCE;
    barrier.Transition.StateAfter  = D3D12_RESOURCE_STATE_ALL_SHADER_RESOURCE;
    cmd->ResourceBarrier(1, &barrier);

    gDumpTarget->width    = static_cast<std::uint32_t>(desc.Width);
    gDumpTarget->height   = static_cast<std::uint32_t>(desc.Height);
    gDumpTarget->rowPitch = rowPitch;
    gDumpTarget->fileName = fileName ? fileName : "color_dump.bmp";
    gDumpTarget->domain   = domain;
    gDumpTarget->recorded = true;
}
#endif

} // namespace

#ifdef TEST
void queueColorDump(void* commandList, void* color, char const* fileName) {
    queueDump(commandList, color, fileName, 0);
}

void queueColorDumpEncoded(void* commandList, void* color, char const* fileName) {
    queueDump(commandList, color, fileName, 1);
}

void queueColorDumpLinear(void* commandList, void* color, char const* fileName) {
    queueDump(commandList, color, fileName, 2);
}

bool flushColorDump(float* maxValue, std::uint32_t* nonZeroWords) {
    if (!gDumpTarget->recorded || !gDumpTarget->staging) {
        return false;
    }
    void*       mapped = nullptr;
    D3D12_RANGE range{0, static_cast<SIZE_T>(gDumpTarget->rowPitch) * gDumpTarget->height};
    if (FAILED(gDumpTarget->staging->Map(0, &range, &mapped)) || !mapped) {
        return false;
    }

    auto const*       src      = static_cast<std::uint16_t const*>(mapped);
    float             peak     = 0.0f;
    double            sum      = 0.0;
    std::uint64_t     values   = 0;
    std::uint64_t     aboveOne = 0;
    std::uint32_t     nzWords  = 0;
    std::size_t const words    = static_cast<std::size_t>(gDumpTarget->rowPitch) * gDumpTarget->height / 2;
    for (std::size_t i = 0; i < words; ++i) {
        if (src[i] != 0) {
            ++nzWords;
        }
        if ((i & 3u) != 3u) { // skip alpha
            float const v = halfToFloat(src[i]);
            if (v > 0.0f) {
                sum += v;
                ++values;
                if (v > 1.0f) {
                    ++aboveOne;
                }
                if (v > peak) {
                    peak = v;
                }
            }
        }
    }
    if (values) {
        nrLog(
            3,
            "[dump] %s domain=%s max=%.3f mean=%.4f above1=%.2f%%",
            gDumpTarget->fileName.c_str(),
            gDumpTarget->domain == 0 ? "linear" : (gDumpTarget->domain == 1 ? "encoded" : "linear-ldr"),
            peak,
            sum / static_cast<double>(values),
            100.0 * static_cast<double>(aboveOne) / static_cast<double>(values)
        );
    }
    std::uint32_t const w           = gDumpTarget->width;
    std::uint32_t const h           = gDumpTarget->height;
    std::uint32_t const bmpRowPitch = (w * 3u + 3u) & ~3u;
    std::uint32_t const dataSize    = bmpRowPitch * h;
    std::uint32_t const fileSize    = 54u + dataSize;

    std::string out(54u, '\0');
    out[0]     = 'B';
    out[1]     = 'M';
    auto put32 = [&out](std::size_t off, std::uint32_t v) { std::memcpy(out.data() + off, &v, 4); };
    put32(2, fileSize);
    put32(10, 54);
    put32(14, 40);
    put32(18, w);
    put32(22, h);
    std::uint16_t const planes = 1, bpp = 24;
    std::memcpy(out.data() + 26, &planes, 2);
    std::memcpy(out.data() + 28, &bpp, 2);
    put32(34, dataSize);

    out.resize(fileSize);
    for (std::uint32_t y = 0; y < h; ++y) {
        auto const* row = reinterpret_cast<std::uint16_t const*>(
            reinterpret_cast<std::uint8_t const*>(src) + static_cast<std::size_t>(gDumpTarget->rowPitch) * (h - 1 - y)
        );
        std::uint8_t* dstRow = reinterpret_cast<std::uint8_t*>(out.data() + 54u + static_cast<std::size_t>(y) * bmpRowPitch);
        for (std::uint32_t x = 0; x < w; ++x) {
            float        r    = halfToFloat(row[x * 4 + 0]);
            float        g    = halfToFloat(row[x * 4 + 1]);
            float        b    = halfToFloat(row[x * 4 + 2]);
            std::uint8_t outR = 0;
            std::uint8_t outG = 0;
            std::uint8_t outB = 0;
            if (gDumpTarget->domain == 0) {
                // Reinhard so highlights stop turning into flat white, then gamma.
                auto const tone = [](float v) { return v / (1.0f + (v > 0.0f ? v : 0.0f)); };
                outR            = toSrgb8(tone(r));
                outG            = toSrgb8(tone(g));
                outB            = toSrgb8(tone(b));
            } else if (gDumpTarget->domain == 2) {
                outR = toSrgb8(r);
                outG = toSrgb8(g);
                outB = toSrgb8(b);
            } else {
                auto const store = [](float v) {
                    if (!(v > 0.0f)) {
                        return std::uint8_t{0};
                    }
                    if (v > 1.0f) {
                        v = 1.0f;
                    }
                    return static_cast<std::uint8_t>(v * 255.0f + 0.5f);
                };
                outR = store(r);
                outG = store(g);
                outB = store(b);
            }
            dstRow[x * 3 + 0] = outB;
            dstRow[x * 3 + 1] = outG;
            dstRow[x * 3 + 2] = outR;
        }
    }
    gDumpTarget->staging->Unmap(0, nullptr);

    std::wstring const path = dumpFilePath(gDumpTarget->fileName);
    if (path.empty()) {
        return false;
    }
    HANDLE file = ::CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    DWORD written = 0;
    bool  ok      = ::WriteFile(file, out.data(), static_cast<DWORD>(out.size()), &written, nullptr) != 0;
    ::CloseHandle(file);
    if (maxValue) {
        *maxValue = peak;
    }
    if (nonZeroWords) {
        *nonZeroWords = nzWords;
    }
    gDumpTarget->recorded = false;
    gDumpTarget->staging.Reset();
    return ok;
}

// Second slot, so a single frame can dump two resources at once (fed vs base).
// Comparing dumps from different frames is useless whenever the camera moves.
void queueColorDump2(void* commandList, void* resource, char const* fileName) {
    gDumpTarget = &gDumps[1];
    queueColorDump(commandList, resource, fileName);
    gDumpTarget = &gDumps[0];
}

void queueColorDumpEncoded2(void* commandList, void* resource, char const* fileName) {
    gDumpTarget = &gDumps[1];
    queueColorDumpEncoded(commandList, resource, fileName);
    gDumpTarget = &gDumps[0];
}

// Generic slot form, so every input of the upscaler can be captured on one frame.
void queueColorDumpN(int slot, void* commandList, void* resource, char const* fileName, int domain) {
    if (slot < 0 || slot > 3) {
        return;
    }
    gDumpTarget = &gDumps[slot];
    queueDump(commandList, resource, fileName, domain);
    gDumpTarget = &gDumps[0];
}

bool flushColorDump2(float* maxValue, std::uint32_t* nonZeroWords) {
    return flushColorDumpN(1, maxValue, nonZeroWords);
}

bool flushColorDumpN(int slot, float* maxValue, std::uint32_t* nonZeroWords) {
    if (slot < 0 || slot > 3) {
        return false;
    }
    gDumpTarget   = &gDumps[slot];
    bool const ok = flushColorDump(maxValue, nonZeroWords);
    gDumpTarget   = &gDumps[0];
    return ok;
}
#endif

#ifdef TEST
void nrSetModDirectory(wchar_t const* directory) {
    gModDirectory = directory ? directory : L"";
    if (!gModDirectory.empty() && gModDirectory.back() != L'\\' && gModDirectory.back() != L'/') {
        gModDirectory.push_back(L'\\');
    }
}
#endif

} // namespace neurodragon::nr
