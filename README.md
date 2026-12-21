# Internet Archive Channel

A native Nintendo Wii browser for the [Internet Archive](https://archive.org): search,
collections, audio, books, images, video and the Wayback Machine. It runs as a Homebrew Channel
app.

**Version 1.1.1** ([CHANGELOG.md](CHANGELOG.md)). Verified in Dolphin and on a
Wii running System Menu 4.3U. Not yet tested: vWii (Wii U) and other System Menu regions.

## Installing

You need a Wii with the Homebrew Channel, an SD card (FAT32), and an internet connection set up in
Wii Settings.

1. Unzip `iachannel.zip` to the root of the SD card. You should end up with
   `sd:/apps/iachannel/boot.dol`, `meta.xml`, `icon.png`, the licence files and a `netsurf/` folder
   (needed for the Wayback Machine).
2. Put the card in the Wii and start **Internet Archive Channel** from the Homebrew Channel.

The app keeps its settings, Wayback bookmarks and cookies, logs and a TLS random seed in
`sd:/apps/iachannel/`.

**Troubleshooting**

- *No network:* check the connection test in Wii Settings → Internet. Settings → Show performance overlay
  shows the network state in the corner.
- *Wayback pages say "429 Too Many Requests":* web.archive.org is rate-limiting; wait a minute.
- Logs for bug reports are in `sd:/apps/iachannel/logs/`.

## Building

Requirements: devkitPro with `devkitPPC`, `libogc` 3.1.0 and `general-tools` (for `bin2s`), plus
CMake ≥ 3.20 and Python 3.

```sh
# 1. Third-party libraries not shipped by devkitPro (installed into deps/, no sudo needed)
tools/build-deps.sh mbedtls mbedtls_host ffmpeg compat images freetype netsurf

# 2. Wii build -> build/wii/*.dol
export DEVKITPRO=/opt/devkitpro DEVKITPPC=/opt/devkitpro/devkitPPC
cmake -S . -B build/wii -DCMAKE_TOOLCHAIN_FILE=$DEVKITPRO/cmake/Wii.cmake -DCMAKE_BUILD_TYPE=Release
cmake --build build/wii                      # spikes + iachannel.dol
cmake --build build/wii --target package     # build/wii/iachannel.zip for the SD card

# 3. Host build (same net code against BSD sockets) + unit tests
cmake -S . -B build/host && cmake --build build/host && (cd build/host && ctest)
```

## Running the app

- **Homebrew Channel:** unzip `build/wii/iachannel.zip` onto the SD card, or
  `WIILOAD=tcp:<wii-ip> tools/wiiload.sh`.
- **Dolphin (from WSL):** `DOLPHIN_DIR=<Dolphin folder> VIDEO_BACKEND=D3D SD_DIR=<dir> tools/run-dolphin.sh
  build/wii/iachannel.dol [seconds]` runs until the timeout (300 s) or `DONE_PATTERN` shows in the log. Put
  `tests/autotest/ui_walkthrough.txt` at `<dir>/apps/iachannel/autotest.txt` to drive it unattended, and add
  `DUMP_FRAMES=True` for screenshots.

## Running the TLS spike

- **Real Wii:** `wiiload build/wii/spike_tls.dol` (set `WIILOAD=tcp:<wii-ip>` and open the Homebrew
  Channel). Results print on screen and go to `sd:/apps/iachannel/spike_tls.log`.
- **Dolphin (from WSL):** `DOLPHIN_DIR=<Dolphin folder> tools/run-dolphin.sh build/wii/spike_tls.dol` runs the
  Windows Dolphin install headless, in a throwaway user folder, and prints the OSReport log.
- **Host:** `build/host/spike_tls`.

## Spikes on the SD card

Send one with `wiiload`, or put it in its own `sd:/apps/<name>/boot.dol`.

| Program | Log |
|---|---|
| `spike_tls.dol` | `sd:/apps/iachannel/spike_tls.log` |
| `spike_net.dol` | `sd:/apps/iachannel/spike_net.log` |
| `spike_video.dol` (reads the files listed in `src/spikes/video_spike.c` from `sd:/apps/iachannel/media/`) | `sd:/apps/iachannel/spike_video.log` |
| `spike_web.dol` | `sd:/apps/iachannel/spike_web.log` |
| `spike_mem.dol` | on screen |

The video spike also needs `tools/build-deps.sh ffmpeg` before building.

## Layout

| Path | Contents |
|---|---|
| `src/app/` | Screens (home, results, item, players, viewer, Wayback), main loop, WiiConnect24 and Wi-Fi |
| `src/ui/` | Immediate-mode widgets, fonts, input, on-screen keyboard, autotest script player |
| `src/core/` | Platform shims (time, mutex), logging, settings |
| `src/net/` | Socket shim (libogc `net_*` / BSD), entropy, mbedTLS, HTTP client |
| `src/ia/` | archive.org API: URLs, JSON parsing, file choice (host-tested) |
| `src/media/` | Range streaming, FFmpeg player, compact MP4 index, audio ring |
| `src/gfx/` | Images (PNG/JPEG), YUV→RGB video textures (TEV) |
| `src/web/` | NetSurf front end and Wayback fetcher |
| `tools/` | Dependency builds, NetSurf patches, Dolphin runner, wiiload, CA bundle and icon tools |
| `src/spikes/` | Feasibility tests from early development (TLS, network, memory, video, web) |
| `wiilib/` | Platform layer: video, GX, input, audio out, memory, SD files and log (from WiiLibs) |
| `third_party/mbedtls_config/` | mbedTLS overrides for the Wii |
| `assets/cacert.pem` | Built-in root CAs (`tools/mk_ca_bundle.py`) |
| `assets/` | Also the fonts, UI art and NetSurf resources |
| `third_party/` | cJSON, newlib shims for NetSurf (`compat/`), NetSurf patches |
| `tests/` | Host unit tests with archive.org fixtures; autotest scripts for the app |
| `dist/` | The Homebrew Channel `meta.xml` and icon |

## License

The source code is MIT ([LICENSE](LICENSE)). The built app links NetSurf
(GPLv2, used for the Wayback viewer), so it is distributed under the GPL-2.0
([LICENSES/GPL-2.0.txt](LICENSES/GPL-2.0.txt)).
The UI font is Noto Sans (SIL OFL 1.1, `assets/fonts/OFL.txt`).

This project is not affiliated with or endorsed by the Internet Archive.

All bundled and linked components are listed in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).

The platform layer in `wiilib/` comes from WiiLibs and is MIT ([wiilib/LICENSE](wiilib/LICENSE)).
