# Zelda64

A Nintendo 64 port of [Zelda3](https://github.com/snesrev/zelda3), the reverse-engineered C
reimplementation of *The Legend of Zelda: A Link to the Past*, built with
[libdragon](https://libdragon.dev/) (stable branch).

## Highlights

- **60 fps RDP-accelerated SNES PPU**: Hardware-accelerated 1:1 pixel rendering (`256×224` Classic or `320×224` Wide) supporting SNES Mode 1 layering, sprites-by-OAM-index compositing, color math, dark dungeon lantern, wavy HDMA, 14-step mosaic, and iris/window effects.
- **Hardware-exact 32 kHz RSP Audio**: Streaming BRR decoding from SPC ARAM with full IIR filter state mixed on the N64 RSP at native 32 kHz stereo.
- **3-Item C-Button HUD (N64 Layout)**: Assign up to three items to **C-Left**, **C-Down**, and **C-Right** in the inventory menu, with Ocarina of Time-style Bow/Bomb ammo counters (green when full) and layout-matched inventory/dialogue button prompts.
- **360° Analog Movement**: Proportional analog stick movement with normalized speed and diagonal facing hysteresis.
- **Ocarina of Time-Style Rumble Pak**: 60 Hz Sigma-Delta PWM rumble manager with distance falloff, automatic screen-shake detection, and triggers for combat, bombs, Hammer, Hookshot, Bow/Rods, Pegasus Boots dashing/bonks, ledge landings, and dungeon shutters.
- **3D Perspective World Map**: Hardware `rdpq` perspective-correct Light & Dark World map with 360° analog panning and 3D-projected native SNES markers.
- **Cartridge SRAM Saves & Options**: Native 256 Kbit cart SRAM for all 3 save files, C-button slots, and persisted `[R] Options`, with an Advanced Homebrew ROM Header declaring `sram256k` and Port 1 Rumble Pak.

## Requirements

- Nintendo 64 (or compatible FPGA/emulator such as Analogue 3D or Ares) with the **8 MB Expansion Pak**
- **Rumble Pak** (optional, enabled by default)
- Your own legally obtained US *A Link to the Past* ROM (`zelda3.sfc`) to extract game resources at build time. The ROM and anything derived from it (`zelda3_assets.dat`, `zelda64.z64`) contain Nintendo IP and must not be distributed.

## Controls

Press **`R`** on the File Select screen to open **`[R] Options`**. Three button layouts are available:

| Action | **N64** *(default)* | **SNES** | **GBA** |
|---|---|---|---|
| Sword | `B` | `A` | `B` |
| Action / Dash / Talk | `A` | `C-Down` | `R` |
| Use Item(s) | `C-Left`, `C-Down`, `C-Right` | `B` | `A` |
| Cycle Items | *(3 direct C-slots)* | `C-Left` / `C-Right` | `C-Left` / `C-Right` |
| World / Dungeon Map | `C-Up` | `C-Up` | `L` |
| Pause / Inventory | `Start` | `Start` | `Start` |

*(Always-on conveniences: press any button to skip the intro, and press Sword/Cancel to cancel Flute/Ocarina bird travel.)*

## Options Menu (`[R] Options`)

All options are persisted to cart SRAM alongside your save files:

| # | Option | Choices | Default | Description |
|---|---|---|---|---|
| 1 | **Button Layout** | `N64` / `SNES` / `GBA` | **N64** | Selects controller mapping, HUD style (3-item C-HUD in N64 mode), pause labels, and in-game dialogue button prompts. |
| 2 | **Control Stick** | `Analog` / `8-Way` | **Analog** | `Analog`: 360° proportional movement; `8-Way`: classic SNES 8-directional movement. |
| 3 | **Boomerang** | `8-Way` / `Analog` | **8-Way** | `8-Way`: classic 8-direction throw (45° sectors); `Analog`: throw in any 360° direction *(requires Control Stick: Analog)*. |
| 4 | **Rumble Pak** | `On` / `Off` | **On** | Ocarina of Time-style N64 Rumble Pak feedback for hits, bombs, items, dashes, landings, and screen shakes. |
| 5 | **Screen** | `Classic` / `Wide` | **Classic** | `Classic`: centered `256×224` 1:1 SNES view; `Wide`: expanded `320×224` 1:1 view. |
| 6 | **Script** | `Classic` / `Modern` | **Classic** | `Modern`: GBA-style modernized naming (Ocarina, Golden Bee, Fairy/Fairies, Pegasus Boots, Sages, Potions, swapped Power/Wisdom pendants, Fire/Ice Rod spacing). |
| 7 | **World Map** | `3D` / `Mode 7` | **3D** | `3D`: N64 `rdpq` perspective world map with analog panning; `Mode 7`: classic SNES map. |
| 8 | **N64 Effects** | `On` / `Off` | **On** | Smooth N64 bilinear radial lantern light, drifting forest mist & Gouraud sunbeams, layered rain & lightning, dungeon torch/sconce glows, and Fire/Ice Rod, Cane, Medallion, and Master Sword blooms. |
| 9 | **Misc Bugfixes** | `On` / `Off` | **On** | Enables upstream `zelda3` fixes for vanilla SNES glitches, softlocks, and visual bugs. |
| 10 | **GBA Item Tweaks** | `Off` / `On` | **Off** | Arrows & Golden Sword break pots (Silver Arrows pierce rows), Hammer breaks small rocks/skulls, Lantern flames damage enemies, Fire Rod pierces rows of bushes. |
| 11 | **Sword Collects** | `Off` / `On` | **Off** | Pick up rupees, hearts, and drops with sword swings. |
| 12 | **No Low HP Beep** | `Off` / `On` | **Off** | Silences the low-health warning beep. |
| 13 | **More Bombs** | `Off` / `On` | **Off** | Allow up to 4 active bombs on screen instead of 2. |
| 14 | **Dash Turning** | `Off` / `On` | **Off** | Change direction while dashing with the Pegasus Boots. |
| 15 | **Perf Overlay** | `Off` / `On` | **Off** | Displays live frame timing stats (`G/A/V/S/B/P` in ms) in the top-left corner. |

## Repository Layout

- `src/`: portable game logic, NMI handling, HLE SPC700 music driver (`spc_player.c`), and APU queue (`audio.c`)
- `snes/`: SNES PPU (`ppu.c`), DMA/HDMA (`dma.c`), and S-DSP (`dsp.c`) models from [LakeSnes](https://github.com/elzo-d/LakeSnes)
- `platform/n64/`: N64 platform layer — RDP PPU, 3D World Map, RSP BRR audio, input/analog, OoT-style Rumble Pak, 3-item C-HUD, `[R] Options` menu, and cart SRAM
- `tools/headless/`: host-side regression harness (`make headless && make test`) verifying bit-exact core gameplay
- `assets/`: Python tools that extract game resources from your US ROM into `zelda3_assets.dat`

## Building

See [BUILDING.md](BUILDING.md).

## License

This project is licensed under the MIT license. See `LICENSE.txt` for details.
