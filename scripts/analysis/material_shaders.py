"""Disassemble the DXBC shaders embedded in a RenderDragon *.material.bin (Windows only).

    python scripts/analysis/material_shaders.py <material.bin> --out <dir> [--grep TEXT]
        -> one <index>-<stage>-<sha8>.asm per distinct shader; prints a one-line summary
           each (stage, size, textures, constant-buffer sizes, whether it matches --grep)

Read-only on the material. Static analysis output is not experiment evidence (AGENTS.md
section 10): cite it from the RE knowledge base, not from an exp record.
"""
import argparse
import ctypes as C
import hashlib
import re
from pathlib import Path


def disassemble(blob):
    out = C.c_void_p()
    if C.WinDLL('d3dcompiler_47').D3DDisassemble(blob, C.c_size_t(len(blob)), 0, None, C.byref(out)) != 0:
        return None
    vtable = C.cast(out, C.POINTER(C.POINTER(C.c_void_p)))[0]
    text = C.string_at(C.WINFUNCTYPE(C.c_void_p, C.c_void_p)(vtable[3])(out)).decode(errors='replace')
    C.WINFUNCTYPE(C.c_ulong, C.c_void_p)(vtable[2])(out)
    return text


def shaders(data):
    seen = set()
    for hit in re.finditer(b'DXBC', data):
        start = hit.start()
        size = int.from_bytes(data[start + 24:start + 28], 'little')
        blob = data[start:start + size]
        if len(blob) != size or size < 32:
            continue
        digest = hashlib.sha256(blob).hexdigest()
        if digest in seen:
            continue
        seen.add(digest)
        text = disassemble(blob)
        if text:
            yield start, digest, text


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument('material')
    parser.add_argument('--out', required=True)
    parser.add_argument('--grep')
    args = parser.parse_args()
    out = Path(args.out)
    out.mkdir(parents=True, exist_ok=True)
    for index, (offset, digest, text) in enumerate(shaders(Path(args.material).read_bytes())):
        stage = next((s for s in ('vs', 'ps', 'cs', 'gs', 'hs', 'ds') if re.search(rf'^{s}_\d_\d', text, re.M)), 'xx')
        name = f'{index:03d}-{stage}-{digest[:8]}.asm'
        (out / name).write_text(text, encoding='utf-8')
        textures = len(re.findall(r'^dcl_resource_', text, re.M))
        buffers = ','.join(re.findall(r'^dcl_constantbuffer \w+\[(\d+)\]', text, re.M))
        lines = text.count('\n')
        mark = ' MATCH' if args.grep and args.grep in text else ''
        print(f'{name} offset={offset} lines={lines} textures={textures} cb=[{buffers}]{mark}')


if __name__ == '__main__':
    main()
