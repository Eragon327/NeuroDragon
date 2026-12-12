"""Assemble a player-facing release package from bin/NeuroDragon.

Two things this deliberately does NOT do (they are the maintainer's job):
  * publish anywhere (no upload, no tag push),
  * supply the NR model NVIDIA never publishes (nvngx_dlssnr.dll).

Everything else the mod needs at run time ships in the zip:

  * fg-runtime/ - Streamline 2.14.16, MIT (vendor/streamline/),
  * ngx/        - nvngx_dlss.dll + nvngx_dlssg.dll, NVIDIA RTX SDKs License,
                  **not** CC0 (official Streamline SDK). load() hard-links them next to the
                  executable, which is the only place NGX looks.

Both directories are hash-pinned: a bin/ built from anything else is refused
instead of shipped quietly.

Usage:
    python scripts/release.py --fetch-ngx
    python scripts/release.py [--dist dist] [--force-tag]

Exit codes: 0 ok, 2 build/product missing, 3 version mismatch with the git tag,
4 release-marker scan failed, 5 an excluded large file leaked into the package,
6 a required notice or vendored runtime is missing or is not the pinned one.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import shutil
import subprocess
import sys
import zipfile
import os
import tempfile
import urllib.request
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BIN = ROOT / "bin" / "NeuroDragon"

# Same marker set docs/agent/evidence/EXP-0260/release-markers.json recorded:
# these must exist in a release build, these must not (they are TEST-only).
RELEASE_MARKERS = ("pivots=", "unmapped=")
TEST_MARKERS = ("turnPose:", "turnPalette:", "prevworld offset: applied",
                "commands.jsonl", "panel-script")
# Files a player must supply themselves; never pack them even if they sit in bin/.
# nvngx_dlss.dll is on this list and still allowed inside ngx/ - see NGX_VENDORED.
PLAYER_SUPPLIED = ("nvngx_dlssnr.dll", "nvngx_dlss.dll")
PLAYER_SUPPLIED_DIRS = ("nr-runtime",)
# ...the one place a player-supplied name is legitimately ours: the vendored NGX
# runtimes. Anything else under that name anywhere else in the package is a leak.
NGX_VENDORED = ("ngx/nvngx_dlss.dll", "ngx/nvngx_dlssg.dll")

# Streamline 2.14.16 (Streamline DK licence = MIT). vendor/streamline/README.md
# carries the upstream release URL and the signed-file table; these are the
# bytes the §5 frame-generation acceptance ran on. `scripts/after_build.lua`
# copies them into bin/ so the package is built from the build, not from here.
STREAMLINE_PINS = {
    "sl.interposer.dll": "b1d7395aebd7b9722841d64dcf7433680020b6a8e421f851c16d5ba0c2182edf",
    "sl.common.dll": "38eea3b4209afc455636ea372b5933d65fcc13becec6c84d101dcfc4d8648f75",
    "sl.dlss_g.dll": "3ed9538df724993bea8a050195a6a78b9c8c8a566d5b05ade477aab3c390e90f",
    "sl.reflex.dll": "443577e869352436ff7ec8f4d9c90418d3e95368436ce219261e0f4f07a38122",
    "sl.pcl.dll": "5698c38e722318681f215c9fe68e45b9bedd51378acc699d8eee26e961e57770",
}

# NVIDIA RTX SDKs Licence (§1.c: object code distributed as part of an
# application). These are NOT CC0 - vendor/ngx/README.md and the licence text
# that ships in the zip say so.
NGX_PINS = {
    "nvngx_dlss.dll": "d00b5b0ab29c3ca101b70c3a5ecb3a01b7ef33766a3383a28a18623083e6123e",
    "nvngx_dlssg.dll": "8d59d49b36410dd6b62fef2503a5871d347415bd85d943fa0848563a95dd50c7",
}

# ZIP paths. Normalize line endings only for hashing across Windows and CI.
NOTICE_PINS = {
    "LICENSE": "a2010f343487d3f7618affe54f789f5487602331c0a8d03f49e9a7c547cf0499",
    "THIRD_PARTY_NOTICES.md": "cc4a0f2334be9f337bdbf96cda0dd221e7db94b01f783dce30c1760aaab0034d",
    "licenses/LeviLamina.COPYING": "3972dc9744f6499f0f9b2dbf76696f2ae7ad8af9b23dde66d6af86c9dfb36986",
    "licenses/LeviLamina.COPYING.LESSER": "e3a994d82e644b03a792a930f574002658412f62407f5fee083f2555c5f23118",
    "licenses/imgui.txt": "c80c5789748d955c4a650562baa0d750494e2c7128c2ca66aaebe2e3c4e198bf",
    "licenses/minhook.txt": "d5c2224982b0b95a16b098a561335fa93f3eaf4d0aa964b7843edb986df78dc8",
    "fg-runtime/LICENSE-Streamline.txt": "c7782fdc4dfc64f7e6b09f37a694dcfa64034b712903986d252b13a08d5849cd",
    "fg-runtime/THIRD_PARTY_NOTICES.md": "7c24ec8f5abd0a7bb0fa4fc35021146fd3bc2a2e7b0ed61e5977aad72d64aea3",
    "ngx/nvngx_dlss.license.txt": "d4216e39ebef5f9b50a6712ebb37beeb5379862a67733a9999c651f21592aaf0",
}


def pack_notices(package: Path) -> None:
    for name, expected in NOTICE_PINS.items():
        base = BIN if name.startswith(("fg-runtime/", "ngx/")) else ROOT
        src = base / name
        if not src.is_file():
            fail(6, f"missing required notice: {src}")
        data = src.read_bytes()
        if hashlib.sha256(data.replace(b"\r\n", b"\n")).hexdigest() != expected:
            fail(6, f"notice changed: {src}; review before updating NOTICE_PINS")
        dst = package / name
        dst.parent.mkdir(parents=True, exist_ok=True)
        dst.write_bytes(data)


def fail(code: int, message: str) -> "NoReturn":  # type: ignore[name-defined]
    print(f"release: {message}", file=sys.stderr)
    raise SystemExit(code)


def sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


SDK_NAME = "streamline-sdk-v2.14.16.zip"
SDK_URL = "https://github.com/NVIDIA-RTX/Streamline/releases/download/v2.14.16/" + SDK_NAME
SDK_SHA256 = "32041e51db0cab709a271b72a352281b690c2abbd669a827809401a5dd23956b"


def fetch_ngx() -> None:
    cache = ROOT / ".cache" / "ngx"
    cache.mkdir(parents=True, exist_ok=True)
    dest = cache / "310.9.16"
    dest.mkdir(exist_ok=True)
    override = os.environ.get("NEURODRAGON_SDK_ZIP")
    if not override and all((dest / n).is_file() and sha256(dest / n) == h
                            for n, h in NGX_PINS.items()):
        print("NGX: verified cached runtimes")
        return
    with tempfile.TemporaryDirectory(dir=cache) as work:
        archive = Path(override) if override else Path(work) / SDK_NAME
        if not override:
            print(f"NGX: downloading {SDK_URL}", flush=True)
            with urllib.request.urlopen(SDK_URL, timeout=120) as response, archive.open("wb") as out:
                shutil.copyfileobj(response, out)
        if not archive.is_file() or sha256(archive) != SDK_SHA256:
            fail(6, f"missing SDK or SHA-256 mismatch: {archive}")
        with zipfile.ZipFile(archive) as sdk:
            for name, expected in NGX_PINS.items():
                path = Path(work) / name
                with sdk.open("bin/x64/" + name) as src, path.open("wb") as out:
                    shutil.copyfileobj(src, out)
                if sha256(path) != expected:
                    fail(6, f"SDK runtime SHA-256 mismatch: {name}")
        for name in NGX_PINS:
            (Path(work) / name).replace(dest / name)
        print(f"NGX: verified SDK and extracted two runtimes to {dest}")


def version_tag() -> str:
    out = subprocess.run(
        ["git", "describe", "--tags", "--abbrev=0", "--always", "--match=v*"],
        cwd=ROOT, capture_output=True, text=True, check=False,
    )
    if out.returncode != 0:
        fail(3, f"git describe failed: {out.stderr.strip()}")
    tag = out.stdout.strip()
    if not tag.startswith("v"):
        fail(3, f"no version tag on this commit (got {tag!r}); tag it before packaging")
    return tag[1:]


def scan_markers(dll: Path) -> None:
    data = dll.read_bytes()
    bad = []
    for marker in RELEASE_MARKERS:
        count = data.count(marker.encode())
        print(f"  release marker {marker!r}: {count}")
        if count < 1:
            bad.append(f"{marker} missing")
    for marker in TEST_MARKERS:
        count = data.count(marker.encode())
        print(f"  TEST marker    {marker!r}: {count}")
        if count != 0:
            bad.append(f"{marker} present (TEST build?)")
    if bad:
        fail(4, "DLL is not a clean release build: " + "; ".join(bad))


def pack_pinned(name: str, package: Path, pins: dict[str, str], label: str) -> None:
    """Copy one vendored runtime directory out of the build, checking every hash."""
    src = BIN / name
    if not src.is_dir():
        fail(2, f"no {src}; run `xmake -y` first "
                "(scripts/after_build.lua copies vendor/ into the build)")
    dst = package / name
    dst.mkdir()
    print(f"  {name}/ ({label}):")
    for file_name, expected in pins.items():
        path = src / file_name
        if not path.is_file():
            fail(6, f"{name}/{file_name} missing from {src}; rerun the build to stage the runtimes")
        actual = sha256(path)
        if actual != expected:
            fail(6, f"{name}/{file_name} in bin/ is {actual}, pinned {expected}; "
                    "vendor/ and this tree disagree - rebuild, do not ship")
        shutil.copy2(path, dst / file_name)
        print(f"    {file_name:<22} {path.stat().st_size:>10} bytes  sha256 ok")


def main() -> int:
    parser = argparse.ArgumentParser(description="Assemble the NeuroDragon release package")
    parser.add_argument("--dist", default="dist", help="output directory (default: dist)")
    parser.add_argument("--force-tag", action="store_true",
                        help="package even if the manifest version differs from the git tag")
    parser.add_argument("--fetch-ngx", action="store_true", help="prepare the verified NGX build cache only")
    args = parser.parse_args()
    if args.fetch_ngx:
        fetch_ngx()
        return 0

    dll = BIN / "NeuroDragon.dll"
    manifest_path = BIN / "manifest.json"
    lang = BIN / "lang"
    if not dll.is_file() or not manifest_path.is_file():
        fail(2, f"no build in {BIN}; run `xmake f -p windows -a x64 -m release --test=n -y && xmake -y` first")

    manifest = json.loads(manifest_path.read_text(encoding="utf-8"))
    version = str(manifest.get("version", ""))
    if not version or version == "0.0.0":
        fail(3, f"manifest version is {version!r}; the build had no version tag")
    tag_version = "0.0.0" if args.force_tag else version_tag()
    if tag_version != "0.0.0" and tag_version != version:
        fail(3, f"manifest version {version} != git tag {tag_version}; rebuild or re-tag")

    digest = sha256(dll)
    size = dll.stat().st_size
    print(f"release: NeuroDragon {version}")
    print(f"  dll    {dll}")
    print(f"  size   {size}")
    print(f"  sha256 {digest}")
    print("  markers:")
    scan_markers(dll)

    dist = (ROOT / args.dist).resolve()
    package = dist / f"NeuroDragon-{version}"
    zip_path = dist / f"NeuroDragon-{version}.zip"
    if package.exists():
        shutil.rmtree(package)
    package.mkdir(parents=True)

    shutil.copy2(dll, package / "NeuroDragon.dll")
    shutil.copy2(manifest_path, package / "manifest.json")
    if lang.is_dir():
        shutil.copytree(lang, package / "lang")
    # The PDB ships inside the zip: a crash report is only resolvable if the
    # symbols travel with the exact DLL the player ran. It costs every player
    # the download size, so it stays optional - a missing PDB only loses the
    # stack traces, not the mod.
    pdb = BIN / "NeuroDragon.pdb"
    if pdb.is_file():
        shutil.copy2(pdb, package / "NeuroDragon.pdb")
    else:
        print("release: bin/ has no NeuroDragon.pdb; the zip carries no symbols")

    pack_pinned("fg-runtime", package, STREAMLINE_PINS, "Streamline 2.14.16, MIT")
    pack_pinned("ngx", package, NGX_PINS, "NVIDIA RTX SDKs Licence, not CC0")

    pack_notices(package)

    leaked = [str(p.relative_to(package)).replace("\\", "/") for p in package.rglob("*")
              if p.is_file() and p.name in PLAYER_SUPPLIED
              and str(p.relative_to(package)).replace("\\", "/") not in NGX_VENDORED]
    leaked += [str(p.relative_to(package)).replace("\\", "/") for p in package.rglob("*")
               if p.name in PLAYER_SUPPLIED_DIRS]
    if leaked:
        fail(5, "player-supplied files leaked into the package: " + ", ".join(sorted(leaked)))

    with zipfile.ZipFile(zip_path, "w", zipfile.ZIP_DEFLATED) as archive:
        for path in sorted(package.rglob("*")):
            archive.write(path, path.relative_to(package))

    print(f"\npackage {package}")
    print(f"zip     {zip_path}  ({zip_path.stat().st_size} bytes)")
    print("  contents:")
    for path in sorted(package.rglob("*")):
        if path.is_file():
            print(f"    {str(path.relative_to(package)):<28} {path.stat().st_size:>10} bytes")
    print("\nplayer must supply (never packed):")
    print("  nvngx_dlssnr.dll  -> mods/NeuroDragon/nr-runtime/  (NR model, ~266 MB; any file name, the build is recognised by its size)")
    print("\nnot done here: signing, uploading, deploying to an instance, or testing in game.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
