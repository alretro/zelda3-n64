# Zelda3-n64

A Nintendo 64 port of [Zelda3](https://github.com/snesrev/zelda3), the reverse-engineered C
reimplementation of *The Legend of Zelda: A Link to the Past*, built with
[libdragon](https://libdragon.dev/).

This repository contains **no copyrighted game data, assets, or ROM files**—only open-source
code (including an asset-free N64 base binary for the online builder). You must supply your own
legally obtained US ROM to extract game resources and build a playable image.

## Online ROM Builder

Want to play without setting up a build environment? Use the **[Online ROM Builder](https://alretro.github.io/zelda3-n64/)** to generate a playable N64 ROM directly in your browser using your own legally obtained US ROM (`zelda3.sfc`). Everything runs locally on your device. Your ROM is never uploaded to a server.

## Highlights

<p align="center">
  <img src="docs/option_wide_off.png" alt="Zelda3-n64 gameplay with 3-item C-button HUD">
  &nbsp;
  <img src="docs/options_menu.png" alt="Zelda3-n64 Options menu">
</p>

- **3-Item C-Button HUD & Flexible Controls**: Assign up to three items directly to **C-Left**, **C-Down**, and **C-Right** (with Ocarina of Time-style Bow and Bomb ammo counters), or switch between **N64**, **SNES**, and **GBA** button layouts with matching inventory and dialogue prompts.
- **360° Analog Movement & Boomerang**: Full 360° analog stick movement and optional 360° analog boomerang aiming, or classic 8-way SNES controls.
- **Rumble Pak Support**: Ocarina of Time-based rumble with distance falloff for combat, bombs, Hammer strikes, Hookshot, Pegasus Boots dashing, etc.
- **Optional N64 Visual Effects**: Use the N64's power to add smooth lantern lighting, drifting Lost Woods mist and sunbeams, layered rain and lightning, dungeon torch and sconce glows, volumetric sunlight in Blind's room, and glowing magic effects for the Master Sword, Rods, Canes, Pendants, and Medallions.
- **Hi-res World Map**: Hardware-rendered world map with analog panning (or classic SNES Mode 7).
- **Classic & Wide Screen Modes**: Full-speed 60 fps gameplay in either the original `256×224` view or an expanded `320×224` "wide" view.
- **Configurable Gameplay & Quality-of-Life Tweaks**: In-game Options menu (from File Select or the Select menu) offering optional GBA-style script and item tweaks, sword item collection, up to 4 active bombs, Pegasus Boots dash turning, low-health beep mute, and vanilla SNES bugfixes.

## Requirements

- Nintendo 64 (or compatible FPGA/emulator such as Analogue 3D or Ares) with the **8 MB Expansion Pak**
- **Rumble Pak** (optional, enabled by default)
- Your own legally obtained US *A Link to the Past* ROM (`zelda3.sfc`) to extract game resources at build time. The ROM and anything derived from it contain Nintendo IP and must not be distributed.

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
| 2 | **Rumble Pak** | `On` / `Off` | **On** | Ocarina of Time-style N64 Rumble Pak feedback for hits, bombs, items, dashes, landings, and screen shakes. |
| 3 | **Screen Size** | `Classic` / `Wide` | **Classic** | `Classic`: centered `256×224` 1:1 SNES view; `Wide`: expanded `320×224` 1:1 view. |
| 4 | **N64 Effects** | `On` / `Off` | **On** | Smooth N64 bilinear radial lantern light, drifting forest mist & Gouraud sunbeams, layered rain & lightning, dungeon torch/sconce glows, and Fire/Ice Rod, Cane, Medallion, and Master Sword blooms. |
| 5 | **Control Stick** | `Analog` / `8-Way` | **Analog** | `Analog`: 360° proportional movement; `8-Way`: classic SNES 8-directional movement. |
| 6 | **Boomerang** | `8-Way` / `Analog` | **8-Way** | `8-Way`: classic 8-direction throw (45° sectors); `Analog`: throw in any 360° direction *(requires Control Stick: Analog)*. |
| 7 | **Script** | `Modern` / `Classic` | **Modern** | `Modern`: GBA-style modernized naming (Ocarina, Golden Bee, Fairy/Fairies, Pegasus Boots, Sages, Potions, swapped Power/Wisdom pendants, Fire/Ice Rod spacing). |
| 8 | **World Map** | `Hi-Res` / `Mode 7` | **Hi-Res** | `Hi-Res`: N64 `rdpq` perspective world map with analog panning; `Mode 7`: classic SNES map. |
| 9 | **Misc Bugfixes** | `On` / `Off` | **On** | Enables upstream `zelda3` fixes for vanilla SNES glitches, softlocks, and visual bugs. |
| 10 | **GBA Item Tweaks** | `On` / `Off` | **On** | Arrows & Golden Sword break pots (Silver Arrows pierce rows), Hammer breaks rocks/skulls Link can lift, Lantern flames damage enemies, Fire Rod pierces rows of bushes. |
| 11 | **Sword Collects** | `Off` / `On` | **Off** | Pick up rupees, hearts, and drops with sword swings. |
| 12 | **No Low HP Beep** | `Off` / `On` | **Off** | Silences the low-health warning beep. |
| 13 | **More Bombs** | `Off` / `On` | **Off** | Allow up to 4 active bombs on screen instead of 2. |
| 14 | **Dash Turning** | `Off` / `On` | **Off** | Change direction while dashing with the Pegasus Boots. |
| 15 | **Link's Hair** | `Pink` / `Brown` / `Blonde` | **Pink** | Customize Link's hair color: `Pink` (vanilla ALTTP), `Brown` (Ocarina of Time), or `Blonde` (Wind Waker). |
| 16 | **Perf Overlay** | `Off` / `On` | **Off** | Displays live frame timing stats (`G/A/V/S/B/P` in ms) in the top-left corner. |

### Screen Size (`Classic` vs `Wide`)

| Classic (`256×224`) | Wide (`320×224`) |
| :---: | :---: |
| ![Classic screen size](docs/option_wide_off.png) | ![Wide screen size](docs/option_wide_on.png) |

### N64 Effects (`Off` vs `On`)

| Off (Classic SNES) | On (N64 Effects) |
| :---: | :---: |
| ![Dungeon torches - N64 Effects Off](docs/option_n64a_off.png) | ![Dungeon torches - N64 Effects On](docs/option_n64a_on.png) |
| ![Lantern lighting - N64 Effects Off](docs/option_n64b_off.png) | ![Lantern lighting - N64 Effects On](docs/option_n64b_on.png) |
| ![Lost Woods mist - N64 Effects Off](docs/option_n64c_off.png) | ![Lost Woods mist - N64 Effects On](docs/option_n64c_on.png) |
| ![Master Sword Grove - N64 Effects Off](docs/option_n64d_off.png) | ![Master Sword Grove - N64 Effects On](docs/option_n64d_on.png) |

## Repository Layout

- `src/`: portable game logic, NMI handling, HLE SPC700 music driver (`spc_player.c`), and APU queue (`audio.c`)
- `snes/`: SNES PPU (`ppu.c`), DMA/HDMA (`dma.c`), and S-DSP (`dsp.c`) models from [LakeSnes](https://github.com/elzo-d/LakeSnes)
- `platform/n64/`: N64 platform layer — RDP PPU, 3D World Map, RSP BRR audio, input/analog, OoT-style Rumble Pak, 3-item C-HUD, `[R] Options` menu, and cart SRAM
- `tools/headless/`: host-side regression harness (`make headless && make test`) verifying bit-exact core gameplay
- `assets/`: Python tools that extract game resources from your US ROM into `zelda3_assets.dat`
- `docs/`: client-side Online ROM Builder and asset-free N64 base binary (`zelda64_base.z64`, containing no game data)

## Building

See [BUILDING.md](BUILDING.md).

## License

This project is licensed under the MIT license. See `LICENSE.txt` for details.
