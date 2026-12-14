# KSDIY ESP32-P4C5 Phone

ESP-Brookesia phone firmware for the KSDIY ESP32-P4C5 4.3" board (480 x 800 panel, ST7102 over MIPI DSI, ST7123 touch),
on top of the board support package [esp32p4c5_bsp](https://github.com/ngttai/esp32p4c5_bsp) (v0.2.1, fetched by the
component manager). It was the `examples/phone` of that repository until v0.1.0 and has its own history since.

## What it does

- **Phone shell**: launcher, status bar, quick settings, lock screen, boot splash, keys or gesture navigation, Vietnamese / English.
- **Settings**: Wi-Fi (saved networks, auto-reconnect), 4G, display & brightness (with the wallpaper), sound, language, date & time (automatic or by hand, automatic time zone, 12/24 h), power, About, and debug pages (system monitor, network, memory and card speed).
- **Apps**: Level, Camera, Gallery, Weather, Music, Radio, Recorder, LED RGB, Video, Files (and USB drive), Second screen, USB camera, AI Assistant, Calculator, 2048.
- **Connectivity**: Wi-Fi through the ESP32-C5 (ESP-Hosted) and 4G through the ML307C module, with Wi-Fi first.
- **microSD**: mounted at `/sdcard` at boot, never formatted.

| Lock screen | Launcher | Settings |
|---|---|---|
| ![Lock screen](docs/images/lock_screen.jpg) | ![Launcher](docs/images/launcher.jpg) | ![Settings](docs/images/settings.jpg) |

| About | Sound page with the volume panel |
|---|---|
| ![About](docs/images/about.jpg) | ![Sound page and volume panel](docs/images/sound_volume.jpg) |

## Documentation

- [docs/features.md](docs/features.md): every app and system behavior in detail (settings, media apps, keys, microSD layout).
- [docs/4g.md](docs/4g.md): mobile data (module, PPP, Wi-Fi first, speed, data counter).
- [docs/architecture.md](docs/architecture.md): source layout, configuration and implementation notes.

## Requirements

- KSDIY ESP32-P4C5 4.3" board (ESP32-P4 rev v3.2, 16 MB flash, 32 MB PSRAM) with the on-board ESP32-C5 running the ESP-Hosted co-processor firmware 2.12.13 (as shipped).
- ESP-IDF v6.1, and Internet access at the first build (the component manager fetches the BSP from GitHub and the other components from the Espressif registry).
- Optional: SC2336 or OV2710 camera on the CSI connector, SIM card in the ML307C module (needs the battery), battery on J2, microSD card, speaker.

## Build and Flash

Run from the root of this repository:

```
idf.py set-target esp32p4
idf.py -p {port} flash monitor
```

To exit the serial monitor, type `Ctrl-]`.

Since v0.1.0 the partition table has a `model` partition (960 KB at `0xF10000`) for the wake word: a board flashed with v0.1.0 needs a full `idf.py flash` (partition table and `srmodels.bin`), not only the app.

With the OTA layout (below) do **not** use `idf.py flash` or `idf.py app-flash` for the phone: ESP-IDF writes "the app" to the first app partition, `factory` (`0x20000`), where the updater lives, and the phone is larger than it (CMake warns about it at every configure). Use `tools/flash_dev.sh [--port {port}]` instead: it writes `build/phone.bin` at the `ota_0` offset of `partitions.csv` and nothing else (`--all` also writes the bootloader, the partition table, a blank `otadata` and `updater/build/updater.bin`; never `nvs`; `--dry-run` only prints the command). `idf.py phone-flash` does the same app-only write. Keep `idf.py monitor` for the log.

## Install by cable the first time (OTA layout)

Releases after v0.3.x have a new partition table: a small SD-card updater in `factory` (`0x20000`, 1 MB) and the phone in `ota_0` (`0x120000`, about 14 MB). The v0.3.x releases (the last one has no OTA) cannot update to it, so **the first install is by cable**. Every release has these files (GitHub Releases, or `tools/release.sh <tag>` makes them in `dist/<tag>/`):

| File | What it is |
|---|---|
| `esp32p4c5_phone-<tag>.bin` | the whole 16 MB flash: bootloader, partition table, blank `otadata`, updater, phone, speech model |
| `esp32p4c5_phone-app-<tag>.bin` | the phone app only (what OTA and the card use) |
| `flash_args`, `flash_args_model` and the small `.bin` files they name | the same pieces by offset |
| `SHA256SUMS`, `release-notes-<tag>.txt` | checksums; versions of `esp_hosted` and `esp-sr` |

**Option A, by offsets (keeps NVS)**: Wi-Fi networks, Xiaozhi activation and settings stay. It is also the way to install a "cable only" release when the `nvs` offset did not change (check `release-notes-<tag>.txt` and `partitions.csv`); use Option B when it did. Put the files of the release in one folder and run, from it:

```
python -m esptool --chip esp32p4 -p {port} -b 460800 write-flash @flash_args
```

`flash_args` writes the bootloader (`0x2000`), the partition table (`0x8000`), a blank `otadata` (`0x10000`), the updater (`0x20000`) and the phone (`0x120000`); it does not write `nvs` (`0x9000`) or the speech model (`0xF10000`). A board that ran v0.1.0 or later already has the model; use `flash_args_model` instead when it does not. The first start enters the updater, which sees that the phone is not marked as started yet and switches to it; the settings are still there.

**Option B, the merged 16 MB image (erases NVS)**: simplest, and it also rescues a board that does not start.

```
python -m esptool --chip esp32p4 -p {port} -b 460800 write-flash 0x0 esp32p4c5_phone-<tag>.bin
```

The image covers the whole flash, NVS included, so **Wi-Fi networks, the Xiaozhi activation and every setting are erased**: enter the Wi-Fi again. The microSD card is not touched.

## Updating by OTA

After the first install the phone updates itself from GitHub; the settings stay.

- **Settings, "Cập nhật phần mềm" (Software update)**: shows the version, checks the channel (stable, or beta when switched on) and downloads the new app to the card (`system/update/`, the card must be in), resuming a cut download and checking its SHA-256. "Install" restarts into the updater, which writes the app to `ota_0` and starts it. If the new app does not start, the previous one is restored automatically; the page then says that the version failed and does not offer it again.
- **Updater menu**: hold **Volume up** (the BOOT key is Volume down) for 3 s at power-on to open the updater. It can install a file from the card, restore the previous version (backed up before every install) or start the phone. The phone also opens it after repeated crashes at start.
- **From a file**: copy an app `.bin` (`esp32p4c5_phone-app-<tag>.bin`) into `system/update/` on the card, then open the updater menu as above. It accepts only an ESP32-P4 app image whose project name is `phone`.
- A release marked "cable only" (a new partition table, bootloader, ESP-Hosted or esp-sr) is not installed over the air: the page shows a notice and the link of the 16 MB image; flash it by cable as in Option B.

Details of the contract between the phone and the updater are in [docs/architecture.md](docs/architecture.md).

## Making a release

`tools/release.sh <tag> --notes-vi TEXT --notes-en TEXT [--cable-only]` builds the `updater` and the phone from a clean `git archive` export of the tag (`--ref REV` for another revision, `--worktree` for a trial build of the working tree), with `version.txt` carrying the version (there is no `.git` in the export), into a separate build directory (your `build/` is not touched). It writes the files above to `dist/<tag>/`, checks the app image with the same code as the phone (chip, project, version) and prints the manifest for `update/stable.json` or `update/beta.json`. `--worktree` builds uncommitted work and needs a `trial-*` tag (it is not a release; add `--draft` for placeholder notes); an existing `dist/<tag>` is only replaced with `--force`. The two `dependencies.lock` files are committed, and a tag export without them fails, so releases use the locked versions. It never commits, tags, pushes or uploads: do that by hand (tag, GitHub Release with the three kinds of assets, then the channel file on `main`).

Rules for a release:

- Never change the offsets or sizes of `nvs`, `otadata` and `factory` in `partitions.csv`: the updater and the settings depend on them.
- A change of the partition table or of the bootloader, of `esp_hosted` (the protocol with the running ESP32-C5 firmware) or of `esp-sr` (it must match the `model` partition) makes the release **`"cable_only": true`**. The versions of both are in `release-notes-<tag>.txt`; compare them with the previous release.
- `min_updater` is `UC_UPDATER_PROTOCOL` (`components/update_core/include/update_core.h`); raise it when the new app needs a newer updater (that is a cable install too, since the updater is in `factory`).

## Third-party assets

- Fonts: Be Vietnam Pro (UI and clock) and Noto Sans CJK (Chinese text of the AI Assistant), SIL Open Font License 1.1, see `components/phone_app_settings/fonts/OFL.txt` and `OFL-NotoSansCJK.txt`.
- ESP-Brookesia (`components/brookesia_core`, Calculator, 2048, Squareline demo), `esp_xiaozhi`, the EAF decoder and the local `esp_driver_sdmmc`: Apache-2.0, from Espressif.
- The eye animations of the AI Assistant (`components/phone_app_assistant/emote/`) are taken from Espressif's "Emote Pack" (https://dl.espressif.com/AE/Emote%20Pack.zip), published by Espressif as open source sample material of `espressif2022/esp_emote_gen_player` (Apache-2.0). The pack itself has no license file.

## Version

The About page shows the version from `git describe` (for example `v0.1.0`, or `v0.1.0-3-gabcdef0-dirty` for a later build). A release build has no `.git`: `tools/release.sh` writes `version.txt`, which ESP-IDF uses for the version.
