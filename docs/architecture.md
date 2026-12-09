# Architecture

Source layout, configuration and implementation notes.

## Layout

- `main/`: `main.cpp` starts the BSP display, the LVGL lock, the phone UI, the app registry and the services below.
- `components/phone_app_settings/`: the Settings app and the phone services:
  - `phone_app_settings.cpp`: Settings app pages.
  - `phone_net.cpp`: Wi-Fi service (saved networks, auto-reconnect, SNTP), `phone_net_online()` (Wi-Fi or 4G).
  - `phone_cell.cpp`: 4G service (module power, SIM, registration, signal, operator, PPP, Wi-Fi first, data counter); `phone_celltest.cpp`: the 4G module test of the Debug page.
  - `phone_power.cpp`: battery polling, power key, power menu (AXP2101 through the BSP); USB power keeps the chip awake.
  - `phone_place.cpp`: place search on OpenStreetMap's Nominatim (one request a second at most, a User-Agent naming the firmware), "lat, lon" parsing; used by Weather.
  - `phone_pm.cpp`: power management (400 MHz, light sleep while the screen is off, `phone_pm_hold()` to stay awake, sleep counts logged at screen on).
  - `phone_lock.cpp`: lock screen and screen power policy.
  - `phone_volume.cpp`: volume keys and volume panel.
  - `phone_audio.cpp`: speaker volume, the confirmation beep, and lending the speaker to the Music, Radio and Video apps and the AI Assistant.
  - `phone_storage.cpp`: microSD mount.
  - `phone_locale.cpp`: language, time zone and small NVS preferences.
  - `fonts/`: UI fonts with Vietnamese glyphs (Be Vietnam Pro, 12 to 28 px, SIL Open Font License, see `fonts/OFL.txt`) and the 120 px digits of the lock screen clock (Be Vietnam Pro Medium).
  - `tools/gen_lv_font.py`: script that generated the UI fonts from the TTF (Python with Pillow).
- `updater/`: the second firmware, an ESP-IDF project of its own (`project(updater)`, not the BSP, no LVGL, no ESP-Hosted: the display is driven directly, 8x16 text) that runs from the `factory` partition. `upd_flow.c` the flows, `upd_flash.c` the `ota_0` writer and checks, `upd_hw.c` keys, PMIC and card, `upd_screen.c` text screen, `upd_menu.c` the menu. It writes `ota_0` and `otadata` only.
- `components/update_core/`: pure C shared by both firmwares and tested on the PC (`test_host/run.sh`): version compare, channel manifest, image header check, `state.json` / `new.json` / `previous.json` parsing, download helpers. `UC_UPDATER_PROTOCOL` (now 1) is the updater version a manifest's `min_updater` is compared with.
- `components/phone_app_settings/phone_update.cpp`: the phone side (confirm, crash-loop counter, channel check, download, install and restore requests, the Settings page data).
- `partitions.csv` (shared by both projects), `update/stable.json` and `update/beta.json` (the channels, read from `main` on GitHub), `tools/release.sh` and `tools/release_check.c` (release build, see the README).
- `components/phone_app_level/`: the Level app.
- `components/phone_app_camera/`: the Camera app.
- `components/phone_app_gallery/`: the Gallery app.
- `components/phone_app_weather/`: the Weather app.
- `components/phone_app_music/`: the Music app (decoders from `espressif/esp_audio_codec`, fetched by the component manager). `music/` holds the ID3 parser, track library and background metadata service, adapted from the author's esp_chatbot_v1 project.
- `components/phone_app_led_rgb/`: the LED RGB app.
- `components/phone_app_recorder/`: the Recorder app.
- `components/phone_app_radio/`: the Radio app. `radio_player.cpp` (GMF simple player, HLS reader, HTTPS with the certificate bundle, spectrum) is ported from MetalioClaw4; `radio_stations.cpp` reads the JSON list. Versions pinned in its `idf_component.yml` keep `esp_audio_codec` 2.6 and `esp_codec_dev` 1.5 of the other apps (`gmf_io` 1.0.1 and later want `esp_codec_dev` 2.0 beta).
- `components/phone_app_video/`: the Video app.
- `components/phone_spectrum/`: the spectrum of the Music and Radio apps (`espressif/gmf_fft`).
- `components/esp_driver_sdmmc/`: a local copy of the ESP-IDF v6.1 SDMMC driver that writes with SET_BLOCK_COUNT (CMD23) instead of the automatic stop command (see its `README_LOCAL.md`).
- `components/phone_app_files/`: the Files app.
- `components/phone_app_assistant/`: the AI Assistant app. `assistant_chat.cpp` is the voice session (Opus from `espressif/esp_audio_codec`), `assistant_emote.cpp` the animated face; `eaf/` holds the EAF animation decoder of `espressif2022/esp_emote_gfx` (Apache-2.0) and `emote/` the eye animations (Espressif Emote Pack, license not confirmed, see the README there).
- `components/esp_xiaozhi/`: Xiaozhi protocol component of esp-iot-solution (Apache-2.0), copied from the author's esp_chatbot_v1 project; the language reported to the server is a Kconfig option here.
- `components/phone_app_usb_camera/`: the USB camera app (UVC class driver from `espressif/usb_host_uvc`, fetched by the component manager).
- `components/phone_app_second_screen/`: the Second screen app (USB device stack from `espressif/esp_tinyusb`, fetched by the component manager).
- `components/brookesia_app_calculator/`, `components/brookesia_app_game_2048/`: Calculator and 2048 from ESP-Brookesia, ported from its speaker system to the phone system. 2048 ignores swipes that start on a screen edge or on the lock screen.
- `components/brookesia_core/`: ESP-Brookesia core (phone system, GUI, stylesheets).
- `components/brookesia_app_squareline_demo/`: Squareline demo app.
- `components/phone_common_net/`: boot-time Wi-Fi for the RainMaker workflow; a no-op here (`CONFIG_RAINMAKER_APP_SUPPORT=n`).
- Board support package: `esp32p4c5_bsp` from GitHub, tag `v0.2.1`, pulled in by `main/idf_component.yml` (git source, `bsp/esp32p4c5_bsp`). To change the BSP alongside the phone, swap the git source for `override_path` to a local clone (the comment in that file shows it).

## Software update (OTA)

Flash layout (`partitions.csv`, 16 MB):

| Name | Offset | Size | Holds |
|---|---|---|---|
| bootloader | `0x2000` | | second-stage bootloader (rollback and factory key on) |
| partition table | `0x8000` | | |
| `nvs` | `0x9000` | 24 KB | settings |
| `phy_init` | `0xF000` | 4 KB | |
| `otadata` | `0x10000` | 8 KB | which app boots and its state |
| `factory` | `0x20000` | 1 MB | the updater |
| `ota_0` | `0x120000` | 0xDF0000 (about 14 MB) | the phone |
| `model` | `0xF10000` | 960 KB | esp-sr speech model |

There is one OTA slot: the updater overwrites `ota_0` from a file on the card, so the card is the only staging area and nothing needs two app slots. `nvs`, `phy_init` and `model` keep the offsets of the older layout (a cable install with offsets keeps settings and model).

Boot sequence. `otadata` blank (first install, or erased by the factory key): the bootloader runs `factory`, the updater sees a valid phone image in `ota_0`, marks it for boot (`esp_ota_set_boot_partition()`, state NEW) and restarts into it. With rollback on (`CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE`) a NEW image that resets before it is confirmed is marked ABORTED by the bootloader, which then boots `factory` again.

The contract between the phone and the updater is `system/update/state.json` on the card: `{"request": "", "result": "", "failed_version": "", "tries": 0}` (`uc_state_parse()` / `uc_state_write()`; every key optional).

- Phone, to ask for an action: writes `state.json` atomically (`.part` file, `fsync`, replace) with `request` = `install` (the staged `new.bin` + `new.json`), `restore` (`previous.bin`) or `menu`, `tries` = 0, `result` empty, `failed_version` kept; only then `esp_ota_set_boot_partition(factory)` (it erases `otadata`) and a restart. It never switches to `factory` without a request.
- Updater: runs the request. Install: checks `new.bin` (size, SHA-256, image header with `uc_image_check()`), the battery, `tries` (at most 3), backs up `ota_0` to `previous.bin` + `previous.json`, writes `ota_0`, reads it back, then `esp_ota_set_boot_partition(ota_0)` and `result` = `installed`. Restore is the same without the backup. It never writes `nvs`, `phy_init` or `model`.
- Phone, after the start: `esp_ota_mark_app_valid_cancel_rollback()` once the system is up (60 s), then clears `request`, sets `tries` = 0, fills `result` (`installed`, `restored`, `failed`, `gave_up`, `cancelled`), shows it once and deletes `new.*`. `failed_version` is kept until the user has seen it. A `state.json` missing but with a valid `state.json.part` is read from the part file (a crash between the write and the replace).
- Test builds only (`sdkconfig.crashtest`, both options default n and refused by `tools/release.sh`): `CONFIG_PHONE_UPDATE_URL_OVERRIDE` lets a first line in `system/update/channel_url.txt` on the card replace the channel URL (stable and beta; plain `http://` allowed, logged at W); `CONFIG_PHONE_UPDATE_CRASH_TEST` aborts 20 s after the UI is up.
- Rollback: when the updater writes `ota_0` (install, card file, restore) it first stores that image's SHA-256 as `probation_sha` in `state.json`; Run phone and the Vol+ entry clear it. `ota_0` ABORTED or invalid at the updater start makes it restore `previous.bin` only when `probation_sha` matches `ota_0` and `previous.bin` is a different image that checks out (result `restored`, `failed_version` set; the phone does not offer that version again). Otherwise (an image started by hand, or nothing to restore) it shows the menu.
- Crash-loop counter: the phone counts boots in RTC memory (`RTC_NOINIT`); a boot that dies (panic, watchdog, brownout) before the 60 s mark adds one, any other start resets it. Three in a row write the request `menu` (mounting the card early; without a card the updater shows a 3 s notice, then runs flow 1) and switch to `factory`.
- Bootloader key: `CONFIG_BOOTLOADER_FACTORY_RESET` with GPIO0 (IO0, volume up) held 3 s at power-on: the bootloader erases `otadata`, so `factory` runs, and the updater reads the flag (`bootloader_common_get_rtc_retain_mem_factory_reset_state()`) and shows the menu. A key held at the updater start does the same. The two firmwares must keep the same RTC retain-memory layout, so both builds carry the same bootloader options (`updater/sdkconfig.defaults` mirrors the phone's).
- Channels: `update/<stable|beta>.json` on `main` (`https://raw.githubusercontent.com/ngttai/esp32p4c5_phone/main/update/<channel>.json`): `version`, `url` (the GitHub release asset `esp32p4c5_phone-app-<tag>.bin`), `size`, `sha256`, `min_updater`, optional `cable_only`, `notes_vi`, `notes_en`. A phone offers it when it is newer than the running version, not `failed_version`, not the skipped one, and `min_updater` <= `UC_UPDATER_PROTOCOL` (`uc_should_offer()`). Until there is a release the files hold the placeholder `v0.0.0`, which no phone offers; an empty file would be reported as a broken manifest.
- Image checks (phone, updater and files copied by hand): `esp_image_header_t` chip ESP32-P4, chip revision inside `min_chip_rev_full` .. `max_chip_rev_full`, `esp_app_desc_t.project_name` = `phone`.

Release rules:

- Do not change the offsets or sizes of `nvs`, `otadata` and `factory` in a release.
- A new partition table or bootloader, a new `esp_hosted` (the protocol with the running ESP32-C5 firmware) or a new `esp-sr` (matches the `model` partition) means `"cable_only": true`: the phone shows the notice and the link of the 16 MB image. `tools/release.sh` records the two versions from `dependencies.lock` in `release-notes-<tag>.txt`.
- A new updater (`UC_UPDATER_PROTOCOL`) can only be installed by cable (it lives in `factory`); a phone that needs it sets `min_updater` higher.
- The release build is a clean export with `version.txt` (ESP-IDF reads it when there is no `.git`); the build directories are separate from `build/`.

## Configuration

- `Phone example → Mount the microSD card at boot` (`CONFIG_PHONE_SD_CARD_MOUNT`, default on).
- The camera sensors SC2336 and OV2710 and the ISP pipeline controller of `esp_video` (auto exposure, white balance, color correction) are enabled in `sdkconfig.defaults`.
- The USB host control transfer size is raised to 4096 bytes in `sdkconfig.defaults`: webcams have configuration descriptors of several kilobytes, and the default 256 bytes makes their enumeration fail.
- TinyUSB has one vendor interface and one HID interface enabled in `sdkconfig.defaults`, for the Second screen app.
- Wi-Fi goes through ESP-Hosted over SDIO; `sdkconfig.defaults` selects the ESP32-C5 as the co-processor.
- 4G: `CONFIG_LWIP_PPP_SUPPORT`, `CONFIG_ESP_NETIF_SET_DNS_PER_DEFAULT_NETIF` and a 1024-byte AT answer buffer (`CONFIG_ESP_MODEM_C_API_STR_MAX`) in `sdkconfig.defaults`.

## Notes

- LVGL is pinned to `^9` (9.5 in the current lock) by `brookesia_core`. A few `lv_part_t` conversions were changed to `LV_PART_MAIN` to build against it.
- The phone takes the default display and touch from LVGL (the BSP registers them), so no extra wiring is needed.
- The stock Brookesia fonts have no Vietnamese glyphs, so `main.cpp` replaces the 12 to 28 px system fonts in the stylesheet with the fonts of the Settings app (Be Vietnam Pro).
- The lock screen and the power menu are drawn on the LVGL system layer, above the Brookesia status and navigation bars.
- The Camera app task runs on core 0: the CSI and DSI controllers share one interrupt, which can only be attached on the core that started the display.
- Scrolling lists stop 36 px above the bottom edge (Weather, Gallery): a touch guard keeps the swipe-up for the navigation bar from scrolling them.
- The slot has no card-detect pin: a card inserted after boot needs a restart.
- The AXP2101 has no battery current measurement, so the About page shows voltage and fuel gauge level only.
- BOOT (GPIO35) is also wired to the DTR line of the CH343P USB-UART bridge: a terminal on that port that asserts DTR reads as "volume down" held.
