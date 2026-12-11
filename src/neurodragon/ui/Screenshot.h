#pragma once

#include <cstdint>
#include <string>
#include <vector>

struct ID3D11Device;
struct ID3D11DeviceContext;
struct ID3D11Texture2D;

// "Finished frame" screenshot for the SR/NR work (docs/K §2.2 item ②, TRP 0.5.3
// replaces Skyrim's own screenshot with the upscaled frame; Bedrock has no such
// function to hook, so this is our own capture instead).
//
// It runs inside the Present hook *before* the panel is drawn, so the file is
// exactly what the screen shows - post-DLSS, post-NR, post-HUD, without the
// overlay - at the output resolution. That makes it the A/B evidence tool for
// sharpening/scale changes as much as a user feature.
namespace neurodragon::ui::screenshot {

// Copies the frame in `buffer` into a PNG under `directory` and returns the path
// written (empty on failure). Present thread only; the GPU readback is
// synchronous, so one capture stalls that frame (the cost is logged).
// `name` overrides the generated `YYYYMMDD-HHMMSS-mmm-N.png` (TEST A/B probe);
// an empty name keeps the product naming.
[[nodiscard]] std::wstring save(
    ID3D11Device*          device,
    ID3D11DeviceContext*   context,
    ID3D11Texture2D*       buffer,
    std::wstring const&    directory,
    std::wstring const&    name = {}
);

// Drops the cached staging texture (called on overlay uninstall).
void releaseCache();

// EXP-0313: the same conversion and the same PNG writer, for a capture that is read
// back outside this module (the engine-queue copy probe). `format` is a DXGI_FORMAT,
// passed as unsigned so this header stays free of the DXGI types.
[[nodiscard]] std::vector<std::uint8_t> convertToBgra8(
    std::uint8_t const* source,
    unsigned            sourcePitch,
    unsigned            width,
    unsigned            height,
    unsigned            format
);

[[nodiscard]] std::wstring saveBgra8(
    std::vector<std::uint8_t>&& bgra,
    unsigned                   width,
    unsigned                   height,
    std::wstring const&        directory,
    std::wstring const&        name = {}
);

} // namespace neurodragon::ui::screenshot
