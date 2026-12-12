# Streamline runtime (vendored)

The five DLLs here are the frame-generation runtime the mod loads from
`mods/NeuroDragon/fg-runtime/`. They are vendored — not downloaded at build
time — so that a release build is reproducible on a machine without network
access and the exact bytes a player runs are the bytes in this commit.

| Upstream | Value |
|---|---|
| Project | [NVIDIA-RTX/Streamline](https://github.com/NVIDIA-RTX/Streamline) |
| Release | `v2.14.16` — `streamline-sdk-v2.14.16.zip` |
| Asset URL | <https://github.com/NVIDIA-RTX/Streamline/releases/download/v2.14.16/streamline-sdk-v2.14.16.zip> |
| Asset size | 276 016 170 bytes |
| Asset sha256 | `32041e51db0cab709a271b72a352281b690c2abbd669a827809401a5dd23956b` |
| Extracted from | `bin/x64/` inside that zip |
| Vendored on | 2026-12-12 |

## Files

| File | Bytes | sha256 |
|---|---|---|
| `sl.interposer.dll` | 652 928 | `b1d7395aebd7b9722841d64dcf7433680020b6a8e421f851c16d5ba0c2182edf` |
| `sl.common.dll` | 843 904 | `38eea3b4209afc455636ea372b5933d65fcc13becec6c84d101dcfc4d8648f75` |
| `sl.dlss_g.dll` | 637 056 | `3ed9538df724993bea8a050195a6a78b9c8c8a566d5b05ade477aab3c390e90f` |
| `sl.reflex.dll` | 388 736 | `443577e869352436ff7ec8f4d9c90418d3e95368436ce219261e0f4f07a38122` |
| `sl.pcl.dll` | 360 064 | `5698c38e722318681f215c9fe68e45b9bedd51378acc699d8eee26e961e57770` |
| `LICENSE-Streamline.txt` | 1 591 | `7b6f23e7d6f3ad6292f9308d2b42cdc3d82ae4e9b2abb55f230279d83bedd43d` |
| `THIRD_PARTY_NOTICES.md` | 14 682 | `cb251639994465f31d2178c16acedf1ff4f9cef1c370a09782ed36d4c86c1dca` |

All five are file version **2.14.16.0**, Authenticode-signed by *NVIDIA
Corporation*, and every signature verifies (the mod refuses to load
`sl.interposer.dll` otherwise — `Streamline::ensureLoaded`). `LICENSE-Streamline.txt`
is the SDK's root `license.txt` (**MIT**); `THIRD_PARTY_NOTICES.md` is its
`3rd-party-licenses.md`.

`scripts/release.py` pins the five DLL hashes above and fails if a rebuilt
`bin/` carries anything else.

## What must not be added here

The same SDK `bin/x64/` directory also contains files this project may **not**
redistribute, so they stay out of the tree and out of every package:

| File | Why not |
|---|---|
| `nvngx_dlss.dll`, `nvngx_dlssd.dll`, `nvngx_dlssg.dll`, `nvngx_deepdvc.dll` | NVIDIA RTX SDK licence (`nvngx_dlss.license.txt`), not MIT; incompatible with this repo's CC0 terms |
| `sl.nvperf.dll` | NVIDIA Nsight Perf SDK licence |
| `NvLowLatencyVk.dll` | NVIDIA Reflex SDK licence (Vulkan only — not used here) |
| `WinPixEventRuntime.dll` | Microsoft; development-time only |
| `sl.imgui.dll`, `sl.deepdvc.dll`, `sl.directsr.dll`, `sl.dlss.dll`, `sl.dlss_d.dll`, `sl.nis.dll` | plugins this mod does not request |
| `nvngx_dlssnr.dll` | **not in any public NVIDIA distribution**; the player supplies it (see `docs/specs/nr.md`) |

The frame-generation runtime `nvngx_dlssg.dll` is not here either: NGX takes it
from the driver (`DriverStore\FileRepository\nvami.inf_amd64_*\nvngx_dlssg.dll`),
so shipping it would only risk a version mismatch with the installed driver.

## Refreshing this directory

```bash
SDK=/path/to/streamline-sdk-v<version>
mkdir -p vendor/streamline
cp "$SDK"/bin/x64/sl.{interposer,common,dlss_g,reflex,pcl}.dll vendor/streamline/
cp "$SDK"/license.txt            vendor/streamline/LICENSE-Streamline.txt
cp "$SDK"/3rd-party-licenses.md  vendor/streamline/THIRD_PARTY_NOTICES.md
sha256sum vendor/streamline/*.dll
```

Then update the table above, the `STREAMLINE_PINS` map in `scripts/release.py`,
and re-run the §5 frame-generation acceptance in `docs/release-checklist.md` —
a Streamline version bump is a live FG change, not a packaging detail.
