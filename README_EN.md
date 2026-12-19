# MHWI-BitesTheDust

[中文](README.md) | [日本語](README_JA.md)

A rewind plugin for Monster Hunter: World Iceborne (PC 15.23.00, DX11). Hold the hotkey and the screen plays backwards; release it and the game resumes from the moment on screen.

## Features

- Hold to rewind up to 10 seconds at 1.75x speed (both adjustable in the ini). On release, the game returns to the nearest rewind point and continues.
- Four styles, cycled with Delete:
  - Default: faded colors and a vignette, with a rewind icon at the bottom right.
  - Plain: no effect.
  - Bites the Dust: pink and violet duotone, a negative flash and a shockwave. If intro material is present, pressing the hotkey first freezes the frame and plays the intro clip, then the rewind starts.
  - Mandom: manga screentone and ink lines; the second hand of a dial at the bottom right turns back with each rewound second.
- A watermark at the top of the screen always shows the plugin name, version and the number of rewinds in the current quest. If the watermark cannot be drawn, rewinding is disabled.
- Disabled online: once another player is detected in the quest, rewinding stays off for that quest.
- Interface in Chinese, English and Japanese.
- No dependency on mhw-tas, mhw-rng or mhw-overlay. The rewind engine is ported from mhw-tas (MIT).

## Installation

1. Install [Stracker's Loader](https://www.nexusmods.com/monsterhunterworld/mods/1982): `dinput8.dll` and `loader.dll` in the game folder.
2. Install [Performance Booster and Plugin Extender](https://www.nexusmods.com/monsterhunterworld/mods/3473) (15.23 version): `!CRCBypass.dll` in `nativePC\plugins`.
3. Extract the Release archive into the game folder. It contains:
   - `winmm.dll` (game folder)
   - `nativePC\plugins\BitesTheDust.dll`
   - `nativePC\plugins\BitesTheDust\`: the intro clip and rewind audio for Bites the Dust

`winmm.dll` is this plugin's preloader. It loads Stracker's Loader early at startup so the rewind engine can hook the game's memory allocators before they are initialized. It cannot be combined with other mods that also use `winmm.dll`, such as SharpPluginLoader.

## Usage

- Recording starts 1.5 seconds after entering a quest.
- Rewind: hold Backspace on the keyboard, or R1+R2 on a controller. Release to continue.
- Switch style: Delete.
- Settings: `nativePC\plugins\BitesTheDust.ini`, created on first run; changes apply within two seconds of saving.
- Log: `nativePC\plugins\BitesTheDust.log`.

### Custom material (optional)

- The intro material for Bites the Dust is in `nativePC\plugins\BitesTheDust\`; replace it with files of the same name:
  - `bites_the_dust.mp4`: a clip shot in front of a green screen. The green screen is keyed out at runtime and the clip is overlaid on the frozen frame. Its own audio can be muted with `clip_audio=0` in the ini.
  - `bites_the_dust.mp3`: played during the rewind.
- Replace sounds by placing WAV files with matching names in `nativePC\plugins\BitesTheDust\sounds\`: `btd_start`, `btd_loop`, `btd_end`, `mandom_start`, `mandom_tick`, `mandom_tock`, `mandom_end`.

## Notes

- Only the game's own state is rewound. Other plugins (such as Better-IN-Q) keep their own state.
- The first rewind point takes about 420 MB of memory. `memory_mb` in the ini defaults to 768, minimum 512.
- Each rewind point causes a hitch of about 35 ms (one every 60 frames by default).
- Not available in DX12 mode.

## Building

Requires [w64devkit](https://github.com/skeeto/w64devkit) (MinGW-w64, static linking).

```sh
bash build.sh             # builds out/BitesTheDust.dll
bash build.sh test        # builds and runs the offline tests
sh preloader/build.sh     # builds preloader/out/winmm.dll
python -I tools/make_zip.py  # packs out/MHWI-BitesTheDust-v*.zip (includes the material in assets/)
```

A local build can also be installed directly (with the game closed, in PowerShell). The DLL, the preloader and the material are installed together; an existing `winmm.dll` in the game folder is backed up first.

```powershell
tools\install-standalone.ps1 -Game 'D:\SteamLibrary\steamapps\common\Monster Hunter World'
```

Local paths go in `build.local.sh` (not committed); defaults are used when it is missing:

```sh
W64DEVKIT=/d/w64devkit         # w64devkit folder
FFMPEG=/path/to/ffmpeg.exe     # generates the green-screen test clip; intro tests are skipped without it
MHW_IMG=/path/to/mhw_1523.img  # decrypted 15.23 game image; image tests are skipped without it
```

## Layout

| Path | Contents |
| --- | --- |
| `assets/` | Intro clip and rewind audio for Bites the Dust (made by the author) |
| `src/` | The plugin: rewind flow, render hook, reverse playback, interface, sounds, intro material |
| `engine/` | Rewind engine (ported from mhw-tas; changes listed in `engine/SOURCE.md`) |
| `preloader/` | `winmm.dll` preloader |
| `test/` | Offline tests: a fake engine and a real D3D11 device run the whole flow; screenshots and sounds go to `out/test/shots` |
| `tools/` | Install and uninstall scripts for development |
| `docs/` | Crash analyses |

## Credits

- [Miraboreasyu/mhw-tas](https://github.com/Miraboreasyu/mhw-tas): rewind engine (MIT, see `engine/LICENSE`)
- [Miraboreasyu/mhw-rng](https://github.com/Miraboreasyu/mhw-rng): game structure addresses
- Stracker's Loader, Performance Booster and Plugin Extender

## License

The code is MIT, see [LICENSE](LICENSE). The `engine/` folder is also covered by `engine/LICENSE`.

The video and audio in `assets/` were made by the author. They are not covered by the MIT license and are provided for use with this plugin only.
