"""Assemble a player-facing release package from bin/NeuroDragon.

Two things this deliberately does NOT do (they are the maintainer's job):
  * publish anywhere (no upload, no tag push),
  * supply the models NVIDIA's licence keeps out of this repo
    (nvngx_dlssnr.dll, nvngx_dlss.dll).

The Streamline runtime *is* packed. Those five sl.*.dll files are MIT, are
vendored under vendor/streamline/ (provenance in its README), and land in
fg-runtime/ so frame generation works on a fresh install. They are hash-pinned:
a bin/ built from anything else is refused instead of shipped quietly.

Usage:
    python scripts/release.py [--dist dist] [--force-tag]

Exit codes: 0 ok, 2 build/product missing, 3 version mismatch with the git tag,
4 release-marker scan failed, 5 an excluded large file leaked into the package,
6 the Streamline runtime is missing or is not the pinned one.
"""
from __future__ import annotations

import argparse
import hashlib
import json
import shutil
import subprocess
import sys
import zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
BIN = ROOT / "bin" / "NeuroDragon"

# Same marker set docs/agent/evidence/EXP-0260/release-markers.json recorded:
# these must exist in a release build, these must not (they are TEST-only).
RELEASE_MARKERS = ("pivots=", "unmapped=")
TEST_MARKERS = ("turnPose:", "turnPalette:", "prevworld offset: applied",
                "commands.jsonl", "panel-script")
# Files a player must supply themselves; never pack them even if they sit in bin/.
PLAYER_SUPPLIED = ("nvngx_dlssnr.dll", "nvngx_dlss.dll")
PLAYER_SUPPLIED_DIRS = ("nr-runtime",)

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
# Shipped next to the DLLs so the MIT terms and the third-party notices travel
# with the binaries they cover.
STREAMLINE_EXTRAS = ("LICENSE-Streamline.txt", "THIRD_PARTY_NOTICES.md")


def fail(code: int, message: str) -> "NoReturn":  # type: ignore[name-defined]
    print(f"release: {message}", file=sys.stderr)
    raise SystemExit(code)


def sha256(path: Path) -> str:
    digest = hashlib.sha256()
    with path.open("rb") as handle:
        for chunk in iter(lambda: handle.read(1 << 20), b""):
            digest.update(chunk)
    return digest.hexdigest()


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


def pack_fg_runtime(package: Path) -> None:
    """Copy the Streamline runtime out of the build, verifying every pinned hash."""
    src = BIN / "fg-runtime"
    if not src.is_dir():
        fail(2, f"no {src}; run `xmake -y` first "
                "(scripts/after_build.lua copies vendor/streamline/ into the build)")
    dst = package / "fg-runtime"
    dst.mkdir()
    print("  fg-runtime (Streamline 2.14.16, MIT):")
    for name, expected in STREAMLINE_PINS.items():
        path = src / name
        if not path.is_file():
            fail(6, f"{name} missing from {src}; the build did not copy vendor/streamline/")
        actual = sha256(path)
        if actual != expected:
            fail(6, f"{name} in bin/ is {actual}, pinned {expected}; "
                    "vendor/streamline/ and this tree disagree - rebuild, do not ship")
        shutil.copy2(path, dst / name)
        print(f"    {name:<18} {path.stat().st_size:>8} bytes  sha256 ok")
    for name in STREAMLINE_EXTRAS:
        path = src / name
        if not path.is_file():
            fail(6, f"{name} missing from {src}; the licence and notices must ship with the DLLs")
        shutil.copy2(path, dst / name)
        print(f"    {name:<18} {path.stat().st_size:>8} bytes")


def main() -> int:
    parser = argparse.ArgumentParser(description="Assemble the NeuroDragon release package")
    parser.add_argument("--dist", default="dist", help="output directory (default: dist)")
    parser.add_argument("--force-tag", action="store_true",
                        help="package even if the manifest version differs from the git tag")
    args = parser.parse_args()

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

    pack_fg_runtime(package)

    leaked = [p.name for p in package.rglob("*")
              if p.name in PLAYER_SUPPLIED or p.name in PLAYER_SUPPLIED_DIRS]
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
    print("  nvngx_dlssnr.dll  -> mods/NeuroDragon/nr-runtime/  (NR model, ~266 MB; any file name, start-up archives it)")
    print("  nvngx_dlss.dll    -> game root, next to the exe   (DLSS-SR payload)")
    print("  nvngx_dlssg.dll   -> not needed; NGX takes it from the driver (DriverStore)")
    print("\nnot done here: signing, uploading, deploying to an instance, or testing in game.")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
