# NGX runtime (fetched at build time, NVIDIA RTX SDKs License — **not** CC0)

These two DLLs are the NGX feature runtimes the mod needs next to
`Minecraft.Windows.exe`. They are **third-party binaries**: they remain under NVIDIA's
**RTX SDKs License** (`nvngx_dlss.license.txt` in this directory).

| Upstream | Value |
|---|---|
| Project | [NVIDIA/DLSS](https://github.com/NVIDIA/DLSS) |
| Release | `v310.9.16` — shipped inside `streamline-sdk-v2.14.16.zip` too (`bin/x64/`) |
| Asset URL | <https://github.com/NVIDIA-RTX/Streamline/releases/download/v2.14.16/streamline-sdk-v2.14.16.zip> |
| Asset sha256 | `32041e51db0cab709a271b72a352281b690c2abbd669a827809401a5dd23956b` |
| License | NVIDIA RTX SDKs License — `nvngx_dlss.license.txt` (26 727 B) |
| Pinned on | 2026-12-12 |

## Files

| File | Bytes | sha256 | Version |
|---|---|---|---|
| `nvngx_dlss.dll` | 58 956 912 | `d00b5b0ab29c3ca101b70c3a5ecb3a01b7ef33766a3383a28a18623083e6123e` | 310.9.16.0 |
| `nvngx_dlssg.dll` | 7 506 544 | `8d59d49b36410dd6b62fef2503a5871d347415bd85d943fa0848563a95dd50c7` | 310.9.16.0 |
| `nvngx_dlss.license.txt` | 26 727 | `3027f23ca5a46dd9cb8183fbd522983a86f64d7daac5982912bf9f214671f294` | — |

Both are Authenticode-signed by *NVIDIA Corporation*.

## Why these may ship at all

The RTX SDKs License §1.c grants distribution of the SDK's object code "as
incorporated in object code format into a software application", under the
§2 requirements. What that means for this project:

- they ride **inside the mod package** as part of the mod, never as a
  stand-alone download (that is §4.b's prohibition);
- `nvngx_dlss.license.txt` travels with them. The text alone does not establish
  compliance: §2.c requires at least equally protective downstream terms and
  protection of user rights. See also §2.d and the SDK exhibit;
- they are **not** relicensed by this repository: they are not CC0, and nothing
  here may be read as putting them under an open-source licence (§4.e). Hence
  this file and the exclusion note in `README.md` §许可.

## Why `nvngx_dlssg.dll` has to be next to the exe

NGX loads `nvngx_dlssg.dll` from the **application directory**; the driver's own
fallback in `DriverStore\FileRepository\nvami.inf_amd64_*\` is an old build
(measured **310.2.1** on 2026-12-12) that reports
`numFramesToGenerateMax = 1`, which caps frame generation at **2x**. The
310.9.16 build in this directory reports 5 (→ 6x). `sl.log` names which one was
loaded:

```
[NGXLoadLibrary:34] Loaded library from path (…\nvngx_dlssg.dll)
[NGXSecureLoadFeature:1621] app 876232C feature dlssg snippet: … version: 310.2.1
```

`utils::ensureApplicationRuntime()` links these two files next to the executable
at load time (hard link, then copy), the same way the NR model is placed. A file
the player already put there is **kept** — their build, their choice.

## What must not be added here

`nvngx_dlssnr.dll` (the neural-rendering model, ~266 MB) is **not** in any
public NVIDIA distribution — neither this SDK nor the DLSS SDK — so no licence
in this repository covers it. It stays player-supplied (`nr-runtime/`). See
`docs/specs/nr.md`.

## Build and refresh

Only this documentation and the license are tracked here. The xmake post-build
step runs `python scripts/release.py --fetch-ngx`. It verifies the two cached
DLLs in `.cache/ngx/310.9.16/` or downloads the pinned official ZIP, verifies
its SHA-256 and extracts only the two production DLLs. To build offline set
`NEURODRAGON_SDK_ZIP` to the original ZIP; an explicit override is always checked.
Release packaging independently checks the staged DLLs and license.

When upgrading, review the new license, update the SDK and runtime pins, cache
version in Python and Lua, notices and this table. Repeat FG acceptance.
