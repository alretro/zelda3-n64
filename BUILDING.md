# Building

## Requirements

- Python 3 with `Pillow` and `PyYAML` (`python3 -m pip install -r requirements.txt`)
- Your US ROM, named `zelda3.sfc`, in the repository root, with SHA256
  `66871d66be19ad2c34c927d6b14cd8eb6fc3181965b6e517cb361f7316009cfb`
- A host C compiler (gcc or clang) for the test harness
- The [libdragon](https://libdragon.dev/) toolchain (stable branch), installed with `N64_INST`
  pointing at it (e.g. `/opt/libdragon`), for the N64 ROM.

## Build the N64 ROM

```sh
make zelda3_assets.dat
make n64   # produces zelda64.z64 (requires 8 MB Expansion Pak, 256 Kbit SRAM)
```

## Test-only headless harness

`tools/headless` is a host build of the game core with no window, input or audio device. It
runs scripted scenarios and prints per-frame hashes of the emulated SNES state (RAM, VRAM,
CGRAM, OAM, SRAM), the rendered frame and the generated audio. The reference hashes in
`tools/headless/ref/` were recorded from the original Zelda3 code. Any change to game
behavior, including byte-order bugs in the big-endian N64 port, shows up as a mismatch.

```sh
make headless   # builds build/host/headless
make test       # runs the scenarios and compares against tools/headless/ref
```

Options are documented at the top of `tools/headless/headless_main.c`. For example:

```sh
build/host/headless --frames 3600 --sram tools/headless/sram_ch7.bin \
    --input tools/headless/test_input.txt --dump-frames 1500,2500 --dump-dir /tmp
```

`--dump-frames` writes PPM screenshots of the given frames.

Only `-I .` is used as an include path. Do not add `-I src`, because `src/features.h` would
shadow the C library's `<features.h>`.
