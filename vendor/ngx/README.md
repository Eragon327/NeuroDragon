# NGX runtime (vendored, NVIDIA RTX SDKs License — **not** CC0)

These two DLLs are the NGX feature runtimes the mod needs next to
`Minecraft.Windows.exe`. They are **third-party binaries**: everything in this
repository is CC0 1.0 *except* them, and they stay under NVIDIA's
**RTX SDKs License** (`nvngx_dlss.license.txt` in this directory).

| Upstream | Value |
|---|---|
| Project | [NVIDIA/DLSS](https://github.com/NVIDIA/DLSS) |
| Release | `v310.9.16` — shipped inside `streamline-sdk-v2.14.16.zip` too (`bin/x64/`) |
| Asset URL | <https://github.com/NVIDIA-RTX/Streamline/releases/download/v2.14.16/streamline-sdk-v2.14.16.zip> |
| Asset sha256 | `32041e51db0cab709a271b72a352281b690c2abbd669a827809401a5dd23956b` |
| License | NVIDIA RTX SDKs License — `nvngx_dlss.license.txt` (26 727 B) |
| Vendored on | 2026-12-12 |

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
  stand-alone download (that is §3.b's prohibition);
- `nvngx_dlss.license.txt` travels with them (§2.c);
- they are **not** relicensed by this repository: they are not CC0, and nothing
  here may be read as putting them under an open-source licence (§3.e). Hence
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

## Refreshing

```bash
SDK=/path/to/streamline-sdk-v<version>
cp "$SDK"/bin/x64/nvngx_dlss.dll "$SDK"/bin/x64/nvngx_dlssg.dll vendor/ngx/
cp "$SDK"/bin/x64/nvngx_dlss.license.txt vendor/ngx/
sha256sum vendor/ngx/*.dll
```

Then update the table above and `NGX_PINS` in `scripts/release.py`, and re-run
the §5 frame-generation acceptance: a newer `nvngx_dlssg.dll` can change the
multiplier cap, which is exactly what players see.
