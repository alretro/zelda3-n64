# Zelda3-n64

A Nintendo 64 port of [Zelda3](https://github.com/snesrev/zelda3), the C reimplementation of *The Legend of Zelda: A Link to the Past*, using [libdragon](https://libdragon.dev/).

This repository contains only open-source code, not Nintendo's game data or assets. You'll need your own legally obtained US ROM (`zelda3.sfc`) to build the game.

## Online ROM Builder

The [Online ROM Builder](https://alretro.github.io/zelda3-n64/) lets you build a playable N64 ROM directly in your browser using your own legally obtained US ROM (`zelda3.sfc`). All processing happens locally on your device; your ROM is never uploaded to a server.

## Features

<p align="center">
  <img src="docs/option_wide_off.png" alt="Gameplay with 3-item C-button HUD">
  &nbsp;
  <img src="docs/options_menu.png" alt="Options menu">
</p>

- **Three item buttons:** Assign items directly to C-Left, C-Down, and C-Right, with ammo counters for bows and bombs.
- **Analog movement:** Full 360-degree movement and optional analog boomerang aiming.
- **Rumble Pak:** Controller vibration for combat, items, movement, and other events.
- **N64 graphical effects:** Optional lantern lighting, forest mist, sunbeams, rain, lightning, torch glows, and magic effects.
- **Widescreen:** Choose the original 256×224 view or an expanded 320×224 view. Both run at (or close to) 60 fps.
- **Multiple control layouts:** Choose N64, SNES, or GBA-style controls, including matching inventory and dialogue prompts.
- **Gameplay options:** Includes GBA-inspired item behavior, alternate scripts, bugfixes, and various gameplay adjustments.

All changes are **optional** and can be toggled on or off in the Options menu.

## Requirements

- Nintendo 64 or compatible emulator/FPGA (including Analogue 3D or Ares).
- 8 MB Expansion Pak.
- Your own legally obtained US *A Link to the Past* ROM (`zelda3.sfc`) for extracting game resources.
- Rumble Pak (optional).

ROMs and extracted game data contain copyrighted Nintendo material and must not be distributed.

## Options Menu

A new in-game Options menu is available from the File Select screen or the Select menu. Press **R** on the File Select screen to open the Options menu. 

| # | Option | Choices | Default | Description |
|---|---|---|---|---|
| 1 | **Button Layout** | `N64` / `SNES` / `GBA` | **N64** | Choose N64, SNES, or GBA-style controls, including matching HUD, inventory and dialogue prompts. |
| 2 | **Rumble Pak** | `On` / `Off` | **On** | N64 rumble feedback for hits, explosions, items, dashes, etc. |
| 3 | **Screen Size** | `Classic` / `Wide` | **Classic** | `Classic`: centered `256×224` SNES view; `Wide`: expanded `320×224` view. |
| 4 | **N64 Effects** | `On` / `Off` | **On** | Use the N64's power to add minor graphical effects, such as smooth lantern lighting, drifting Lost Woods mist and sunbeams, layered rain and lightning, dungeon torch and sconce glows, volumetric sunlight in Blind's room, and glowing magic effects for the Master Sword, Rods, Canes, Pendants, and Medallions. |
| 5 | **Control Stick** | `Analog` / `8-Way` | **Analog** | `8-Way`: classic SNES 8-directional movement; `Analog`: 360° analog movement. |
| 6 | **Boomerang** | `8-Way` / `Analog` | **8-Way** | `8-Way`: classic 8-direction throw; `Analog`: throw in any 360° direction *(requires Control Stick: Analog)*. |
| 7 | **Script** | `Modern` / `Classic` | **Modern** | `Modern`: GBA-style modernized naming (Ocarina, Golden Bee, Fairy/Fairies, Pegasus Boots, Sages, Potions, swapped Power/Wisdom pendants, Fire/Ice Rod names). |
| 8 | **World Map** | `Hi-Res` / `Mode 7` | **Hi-Res** | `Hi-Res`: N64-rendered world map with analog panning; `Mode 7`: classic SNES map. |
| 9 | **Misc Bugfixes** | `On` / `Off` | **On** | Enables various fixes for glitches, softlocks, and visual bugs. |
| 10 | **GBA Item Tweaks** | `On` / `Off` | **On** | GBA-style item behavior. Arrows and Golden Sword break pots (Silver Arrows pierce rows), Hammer breaks rocks/skulls, Lantern flames damage enemies, Fire Rod burns rows of bushes. |
| 11 | **Sword Collects** | `Off` / `On` | **Off** | Pick up rupees, hearts, and drops with sword swings. |
| 12 | **No Low HP Beep** | `Off` / `On` | **Off** | Silences the low-health warning beep. |
| 13 | **More Bombs** | `Off` / `On` | **Off** | Allow up to 4 active bombs on screen instead of 2. |
| 14 | **Dash Turning** | `Off` / `On` | **Off** | Change direction while dashing with the Pegasus Boots. |
| 15 | **Link's Hair** | `Pink` / `Brown` / `Blonde` | **Pink** | Customize Link's hair color: `Pink` (vanilla ALTTP), `Brown` (Ocarina of Time), or `Blonde` (Wind Waker). |
| 16 | **Perf Overlay** | `Off` / `On` | **Off** | Displays live frame timing stats. |

### Controls

Three button layouts are available:

| Action | **N64** *(default)* | **SNES** | **GBA** |
|---|---|---|---|
| Sword | `B` | `A` | `B` |
| Action / Dash / Talk | `A` | `C-Down` | `R` |
| Use Item(s) | `C-Left`, `C-Down`, `C-Right` | `B` | `A` |
| Cycle Items | *(3 direct C-slots)* | `C-Left` / `C-Right` | `C-Left` / `C-Right` |
| World / Dungeon Map | `C-Up` | `C-Up` | `L` |
| Pause / Inventory | `Start` | `Start` | `Start` |
| Select Menu | `Z` | `Z` | `Z` |

### Screen Size

| Classic (`256×224`) | Wide (`320×224`) |
| :---: | :---: |
| ![Classic screen size](docs/option_wide_off.png) | ![Wide screen size](docs/option_wide_on.png) |

### N64 Effects

| Off | On |
| :---: | :---: |
| ![Dungeon torches off](docs/option_n64a_off.png) | ![Dungeon torches on](docs/option_n64a_on.png) |
| ![Lantern lighting off](docs/option_n64b_off.png) | ![Lantern lighting on](docs/option_n64b_on.png) |
| ![Lost Woods mist off](docs/option_n64c_off.png) | ![Lost Woods mist on](docs/option_n64c_on.png) |
| ![Master Sword Grove off](docs/option_n64d_off.png) | ![Master Sword Grove on](docs/option_n64d_on.png) |

## Building

See [BUILDING.md](BUILDING.md) for build instructions.

## License

Licensed under the MIT License. See [LICENSE.txt](LICENSE.txt).