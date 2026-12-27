#!/usr/bin/env python3
"""Build the GitHub Pages patcher payload in docs/:
  - docs/zelda64_base.z64  : Asset-free N64 base ROM (truncated at zelda64.dfs offset; 0 bytes of SNES data)
  - docs/assets_scripts.zip: Open-source Python extractor scripts from assets/
"""

import os
import struct
import sys
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
ROM_PATH = os.path.join(ROOT, "zelda64.z64")
DOCS_DIR = os.path.join(ROOT, "docs")
BASE_OUT = os.path.join(DOCS_DIR, "zelda64_base.z64")
SCRIPTS_ZIP = os.path.join(DOCS_DIR, "assets_scripts.zip")

ASSET_FILES = [
    "compile_music.py",
    "compile_resources.py",
    "decode_music.py",
    "extract_music.py",
    "extract_resources.py",
    "palette_usage.bin",
    "restool.py",
    "sprite_sheet_info.py",
    "sprite_sheets.py",
    "tables.py",
    "text_compression.py",
    "util.py",
]


def find_dfs_offset(rom: bytes) -> int:
    toc_pos = rom.find(b"TOC0")
    if toc_pos < 0:
        raise RuntimeError("Could not find libdragon TOC0 header in zelda64.z64")
    # TOC0 header: magic(4), toc_size(4), entry_size(4), entry_count(4)
    _, _, entry_size, entry_count = struct.unpack(">4sIII", rom[toc_pos : toc_pos + 16])
    for i in range(entry_count):
        eoff = toc_pos + 16 + i * entry_size
        file_offset = struct.unpack(">I", rom[eoff : eoff + 4])[0]
        name = rom[eoff + 4 : eoff + entry_size].split(b"\x00", 1)[0].decode("ascii", errors="ignore")
        if name == "zelda64.dfs":
            return file_offset
    raise RuntimeError("Could not find zelda64.dfs entry in TOC0")


def main() -> int:
    if not os.path.exists(ROM_PATH):
        print(f"Error: {ROM_PATH} not found. Run 'make n64' first.", file=sys.stderr)
        return 1

    rom = open(ROM_PATH, "rb").read()
    dfs_offset = find_dfs_offset(rom)
    base_rom = rom[:dfs_offset]

    # Sanity check: ensure DragonFS / asset data is completely stripped.
    if b"DragonFS 2.0" in base_rom:
        raise RuntimeError("Sanity check failed: DragonFS header found inside zelda64_base.z64")

    os.makedirs(DOCS_DIR, exist_ok=True)
    with open(BASE_OUT, "wb") as f:
        f.write(base_rom)

    assets_dir = os.path.join(ROOT, "assets")
    with zipfile.ZipFile(SCRIPTS_ZIP, "w", compression=zipfile.ZIP_DEFLATED) as zf:
        for name in ASSET_FILES:
            src = os.path.join(assets_dir, name)
            if not os.path.exists(src):
                raise RuntimeError(f"Missing required asset script: {src}")
            zf.write(src, arcname=f"assets/{name}")
        font_png = os.path.join(ROOT, "other", "3x5_font.png")
        if os.path.exists(font_png):
            zf.write(font_png, arcname="other/3x5_font.png")

    print(f"Wrote {BASE_OUT} ({len(base_rom):,} bytes, dfs_offset=0x{dfs_offset:x})")
    print(f"Wrote {SCRIPTS_ZIP} ({os.path.getsize(SCRIPTS_ZIP):,} bytes, {len(ASSET_FILES)} files)")
    return 0


if __name__ == "__main__":
    sys.exit(main())
