# Zelda64

A Nintendo 64 port of [Zelda3](https://github.com/snesrev/zelda3), the reverse-engineered C
reimplementation of *The Legend of Zelda: A Link to the Past*. The N64 platform layer uses
[libdragon](https://libdragon.dev/) (stable branch).

> **Status: work in progress.** The repository has been pruned to the portable game core.
> The N64 platform layer (video, audio, input, SRAM) is being added in stages; see the
> port plan below.

## About

The game logic is around 70-80 kLOC of C that reimplements every part of the original game.
It runs on an emulated SNES memory image and register-level models of the SNES hardware:

- `src/`: game logic, NMI handling, the HLE SPC700 music driver (`spc_player.c`) and the APU queue (`audio.c`)
- `snes/`: software PPU renderer (`ppu.c`), DMA/HDMA registers (`dma.c`), S-DSP (`dsp.c`), from [LakeSnes](https://github.com/elzo-d/LakeSnes) with speed optimizations
- `src/platform.h`: the services each platform must provide (fatal errors, APU locking, cart SRAM)
- `tools/headless/`: test-only host harness for regression testing (see below)
- `assets/`: Python tools that extract game resources from your ROM into `zelda3_assets.dat`

You need your own copy of the US ROM to extract the game resources. The ROM and anything
derived from it (`zelda3_assets.dat`, built N64 ROMs) contain Nintendo data and must not be
distributed.

## Port targets

- Nintendo 64 with the **8 MB Expansion Pak required**
- The original software SNES PPU renderer and the original SPC/DSP audio
- Normal in-game SRAM saves using 32 KB cart SRAM. No save states.
- Controls: C-Up = SNES X (map), C-Down = SNES Y (item). C-Left, C-Down and C-Right are planned
  to become independently assignable item buttons.

Removed from the original project: the SDL/OpenGL desktop frontend, keyboard/gamepad
configuration (`zelda3.ini`), MSU-1 audio and its Opus decoder, save states/replays, and the
65816 verification emulator.

## Building

See [BUILDING.md](BUILDING.md).

## License

This project is licensed under the MIT license. See 'LICENSE.txt' for details.
