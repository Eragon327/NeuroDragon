# NeuroDragon third-party notices

CC0 1.0 Universal (LICENSE) covers only NeuroDragon's own code and documentation.
Third-party headers, code, binaries and other materials retain their own terms.
Paths below refer to the release ZIP unless noted otherwise.

## NVIDIA Streamline 2.14.16

The Streamline headers in src/neurodragon/fg/streamline-sdk and the interposer,
common, DLSS-G, Reflex and PCL components retain NVIDIA's MIT notice. See
fg-runtime/LICENSE-Streamline.txt and fg-runtime/THIRD_PARTY_NOTICES.md
(source tree: vendor/streamline/). The latter is Streamline's upstream notice.

## NVIDIA DLSS / NGX 310.9.16

The NVIDIA RTX SDKs License applies to ngx/nvngx_dlss.dll and ngx/nvngx_dlssg.dll.
See ngx/nvngx_dlss.license.txt (source tree: vendor/ngx/). These binaries are
not CC0 or MIT. This package grants no standalone redistribution rights.

## Libraries linked into NeuroDragon

- [Dear ImGui v1.91.9](https://github.com/ocornut/imgui/tree/v1.91.9): MIT;
  see licenses/imgui.txt.
- [MinHook v1.3.4](https://github.com/TsudaKageyu/minhook/tree/v1.3.4): BSD-2-Clause;
  see licenses/minhook.txt, including the HDE notices.

## LeviLamina

NeuroDragon uses [LeviLamina 26.51.7](https://github.com/LiteLDev/LeviLamina/tree/v26.51.7).
The loader is installed separately. Its open-source portions are licensed under
GNU LGPL v3; see licenses/LeviLamina.COPYING.LESSER and licenses/LeviLamina.COPYING.
This statement does not extend to closed-source components.
