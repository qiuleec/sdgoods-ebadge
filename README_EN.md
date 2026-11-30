[![中文](https://img.shields.io/badge/lang-中文-red)](README.md) [![English](https://img.shields.io/badge/lang-English-blue)](README_EN.md)

# E-Badge · EBADGE

> The "electronic badge" app for the SDGOODS badge: **the device opens its own hotspot, you upload images from a phone browser, and the screen plays them as a slideshow**. No app to install, no cloud.

[![Platform: Apache-2.0](https://img.shields.io/badge/platform-Apache--2.0-blue.svg)](LICENSE)
[![Apps: Apache-2.0](https://img.shields.io/badge/apps-Apache--2.0-blue.svg)](LICENSING.md)

---

## What it is

The official e-badge relies on BLE pairing + a WeChat mini-program + the cloud, with a private transfer protocol. This app takes a simpler route: **the badge is the hotspot, the phone is the remote.** Join the badge's Wi-Fi, open a web page, pick images, and they show up on screen and cycle automatically.

| On the badge (image / GIF slideshow) | Tap the screen to see the device address / current IP |
|---|---|
| ![On device](screenshot/app-poster.jpg) | ![Device IP](screenshot/app-ip.jpg) |

The phone page (open `http://192.168.4.1/`) has an upload zone at the top (tap or drag, multi-select), a "transfer mode" card in the middle where you can enter an SSID/password so the badge joins the same router, and an "already on the badge" grid at the bottom with thumbnails, delete buttons and a slideshow-interval dropdown.

Static images and **GIF animations** are supported: up to 32 files, 4 MB each (16 MB appdata in total).

---

## Usage

### 1. Start the transfer service

Inside the app, **tap anywhere on the screen** (< 600 ms). A footer overlay appears:

```
JOIN WIFI
SDGOODS-BADGE-A1B2

OPEN
http://192.168.4.1/
```

The SSID is `SDGOODS-BADGE-` plus the last 4 hex digits of the MAC; the password is fixed at **`sdgoods8`**.

### 2. Upload from the phone

Join that hotspot and open `http://192.168.4.1/` in a browser. Tap "select images" (multi-select works, drag-and-drop too). The page lists uploaded files as thumbnails, with delete buttons and an interval dropdown (off / 3 / 5 / 10 / 30 / 60 s).

### 3. Optionally join your own router

The web page has a "join the same Wi-Fi" card: enter SSID and password and the badge joins your router while keeping its own hotspot (APSTA). Once it has an IP, the on-screen footer shows its LAN address, e.g. `DEVICE IP / http://192.168.0.132/`. After that, a phone on the same Wi-Fi can upload **without switching hotspots**. 

The badge already gets its Wi-Fi from the launcher, so this app **reuses the system STA credentials** (`esp_wifi_get_config(WIFI_IF_STA)`) whenever they exist and only falls back to its own copy otherwise. The on-screen address is not taken from a single `IP_EVENT_STA_GOT_IP` either — that event may fire before the app subscribes — so the current IP is re-read from the netif every frame.

### Gestures

| Gesture | Effect |
|---|---|
| Tap (< 600 ms) | Toggle the transfer service; if it's already running, re-show the address overlay (auto-hides after 5 s) |
| Swipe left / right (≥ 30 px) | Previous / next image (flips as soon as the threshold is crossed, not on release) |
| Long press 1.2 s | Leave the app (returns to launcher in multi-app mode) |
| Swipe down within the top 55 px | Handed to the platform control center (volume / brightness / battery / about / power) |
| Power key (one short press) | If the address overlay is showing, just hide it; otherwise leave the app |

---

## HTTP API

The device runs the stock `esp_http_server` on port 80:

| Method & path | Purpose |
|---|---|
| `GET /` | The embedded page (~13 KB, all CSS/JS inline, no external requests) |
| `GET /list` | `{"interval":5,"files":[{"name":"...","gif":false,"raw":true}]}` (`Cache-Control: no-store`) |
| `POST /upload?name=<file>` | **Raw body** upload (not multipart); the device streams it to disk |
| `POST /delete?name=<file>` | Delete; returns 404 when the file doesn't exist |
| `POST /interval?sec=<n>` | Set the slideshow interval |
| `GET /img?name=<file>` | Fetch a file back (used for thumbnails; `.bin` is decoded client-side from its 4-byte header) |
| `GET/POST /wifi` | Read/write the router configuration |

---

## Why the screen stores `.bin`, not JPG/PNG

Every `lv_img_set_src()` decodes the whole PNG **on the LVGL thread**. A 360×360 image measured **200 ms to 2 s** on the real device — page flips felt dead. So the web page converts non-GIF images to **LVGL native raw565** before uploading:

- 4-byte header: `cf | w << 10 | h << 21`, with `cf = 4` (`LV_IMG_CF_TRUE_COLOR`)
- Pixels: a 360×360 canvas (content scaled and centred by the rule below), RGB565, written **in `lv_color_t` memory layout** (this project has `CONFIG_LV_COLOR_16_SWAP=y`, and green is 6 bits: `b0 = (g>>5)&7 | ((r>>3)&31)<<3`, `b1 = (b>>3)&31 | ((g>>2)&7)<<5`)
- Images are **scaled to fit the round screen** (the panel is a 360×360 circle, so the four corners are physically cut away): `k = 360 / sqrt(w² + h²)`, making the image diagonal equal the screen diameter so its corners land exactly on the circle, centred with black padding. A square image caps out at 254×254. Filling 360×360 instead crops a large chunk of every corner, regardless of the resolution you upload
- Never takes LVGL's zoom transform path, which renders nothing (black screen) for raw565 on this hardware
- A 4×4 Bayer dither breaks up 16-bit banding

After the change, flips went from 1–2 s to **18–233 ms** (mostly 60–190 ms), with zero decode on the device.

GIFs are still limited to 16-bit colour, but are **never decoded on the device at runtime**: after upload the badge converts each GIF into its own `.banim` (every frame pre-scaled to the round-screen fit above, RGB565, stored as consecutive frames). Playback just swaps a pointer inside PSRAM — zero decoding.

`POST /upload` of a `.gif` shows nothing at first: the badge converts it in the background (`CONVERTING ANIMATION...` on screen), then swaps it in and deletes the source `.gif`. Expect a few seconds before it animates; in exchange playback is smooth.

Why this is required (measured on the real device): LVGL's `lv_gif` decodes LZW per frame *on the LVGL thread*. A 540×569 / 20-frame GIF cost **397 ms per frame** (`lvgl jank: gap=400ms self=397ms`), saturating the UI thread. That single cause produced three symptoms at once: roughly 2 fps playback, dead top/bottom gestures, and a stalled slideshow. With `.banim` each frame is one full-screen redraw (~15 ms) and jank logs stay at zero lines during playback.

Conversion runs in a background task. Writing FAT on this flash measures ~70 KB/s, hence:

- Frames are stored at the **round-screen fit size** (not a 360×360 canvas): a square image becomes 254×254 = 129 KB per frame; a 6-frame, 120 ms GIF took **11.5 s** to convert on the real device
- Frame cap **10** (about 1.3–2.6 MB): flash writes disable the cache, and more than that becomes visibly laggy
- Looping GIFs are truncated at their real frame count (gifdec keeps emitting frames for a loop, so capping alone stored a 6-frame GIF as 10 frames)

A static `.bin` is read once into a PSRAM buffer (`heap_caps_malloc(..., MALLOC_CAP_SPIRAM)`) instead of letting LVGL's file decoder re-read 259 KB on every redraw — that cost 200 ms+ per repaint and held the FatFs lock, starving uploads.

Web thumbnails use `GET /thumb?name=`: the device reads frame 0, scales it to 132×132 and encodes a JPEG with jpegenc (~4 KB / 0.4 s), instead of downloading the whole file (a large animation is 2.5 MB, which a single-threaded httpd can only serve by blocking everything else).

Conversion runs in a **background task** (~2 s, screen shows `CONVERTING ANIMATION...`), and the original `.gif` is deleted on success. Frames are capped at 10 (2.6 MB): writing flash disables the instruction cache, and more than that becomes noticeable.

---

## Hardware and toolchain

| Item | Requirement |
|---|---|
| Device | SDGOODS electronic badge (ESP32-S3-R8, 8 MB PSRAM, 32 MB flash, 360×360 round LCD, CST816 touch) |
| ESP-IDF | **v5.5.x** (verified on v5.5.4) |
| Target | `esp32s3` |
| Components | `esp_http_server`, `fatfs`, `esp_wifi`, `bt` |
| Data directory | `/appdata/EBADGE/badge/` — the app id is taken from `esp_app_get_description()->project_name`, **never hard-coded** |
| On-screen text | ASCII only (the subset fonts are 14/16 px; large Chinese text has missing glyphs) |

---

## Build and flash

Set up the toolchain per [`docs/ENVIRONMENT.md`](docs/ENVIRONMENT.md) (Python ≥ 3.8, ESP-IDF 5.5.x), then:

```bash
python tools/check_env.py            # environment self-check
tools/build.sh                       # build (default build_pub)
tools/build.sh -B build_ebadge       # build into another directory
tools/build.sh flash                 # build + flash
tools/pack_app.py -i build_ebadge/EBADGE.bin -o dist   # pack a store-ready app image
```

**Windows note:** `gen_app_info.py` is invoked by ninja as a bare `python3`, which the Microsoft Store stub often hijacks on Windows. Put a real Python first on PATH, or drop a `python3.cmd` shim into the build directory that forwards to the real interpreter and prepend that directory to PATH.

Flashing writes only the app partition:

```bash
python -m esptool --chip esp32s3 -p <port> -b 115200 \
  --before default_reset --after hard_reset write_flash \
  0x0 platform/prebuilt/bootloader.bin \
  0x8000 platform/prebuilt/partition-table.bin \
  0x10000 build_ebadge/EBADGE.bin
```

> ⚠️ **Opening the serial port resets the device back to the home screen.** Any on-device automation (send a key → start hotspot → HTTP → screenshot) must happen in **one process, one serial connection**.

---

## Layout

```
main/apps/
├── ui_badge.c        # ★ UI: full-screen image/animation, gesture state machine, address overlay
├── badge_anim.c      # GIF → .banim conversion + zero-decode playback (cache / preload)
├── badge_httpd.c     # ★ hotspot + esp_http_server + embedded page (with the transcoding JS)
├── badge_store.c     # ★ media store: FATFS streaming writes, monotonic NVS sequence, LVGL FS driver
├── apps_registry.c   # app registration + power-key "one level back" hook
└── app_template.c    # template for new apps
components/                 # platform layer (drivers/LVGL/touch/audio/shell/fonts — don't modify)
components/sdgoods_launcher/# platform layer (launcher + control center — don't modify)
platform/                   # ★ platform-managed: partition table and prebuilt bootloader
tools/                      # check_env / build / screenshot_recv / pack_app ...
```

---

## Implementation notes

- **Self-registered LVGL file driver**: `sdkconfig` has `LV_USE_FS_FATFS/STDIO/POSIX` all off, and changing sdkconfig would drag in platform config. So `badge_store.c` registers a driver on the letter `S` at runtime (`lv_fs_drv_register`), letting LVGL open `S:/appdata/...` directly. **`cache_size` must be 512, not 0**: LVGL's gifdec reads byte-by-byte via `lv_fs_read`; without caching every byte goes through VFS+FATFS and frames take 80 ms.
- **Monotonic NVS sequence**: the filename prefix is not boot uptime in seconds (it resets on reboot, so new images sort before old ones) but an NVS counter, advanced at boot to "highest existing prefix + 1".
- **Show the new image immediately**: `ui_badge_poll()` compares against `s_known_count` — the count that was last *drawn*. Comparing rescan-before/after doesn't work because `badge_store_writer_close()` already rescans internally.
- **Don't block the UI when starting the hotspot**: `badge_httpd_start()` takes 1.0–1.4 s synchronously, so it runs in its own FreeRTOS task and posts back with `sdgoods_lvgl_post()`. Otherwise the symptom is "taps only work the first time, and take 1–2 s".
- **Throughput**: a fixed AP channel fights the STA radio and measured 8–14 KB/s. With `wc.ap.channel = 0` (follow the STA) plus `esp_wifi_set_ps(WIFI_PS_NONE)`, a 259 KB upload went from 18.5 s to 3.56 s (~71 KB/s).
- **Gestures**: LVGL event callbacks proved unreliable with fast real-finger swipes (only 1–3 samples, and the event path varies with speed), so `ui_badge_poll()` polls `sdgoods_touch_get_state()` / `sdgoods_touch_get_point()` and tracks down → move → up itself. Anything starting within the top 55 px is discarded so the control center keeps working.
- **No caching**: `GET /list` and `GET /img` both send `Cache-Control: no-store`; otherwise the page keeps showing a stale list after a delete, which looks like "it won't delete".

---

## Relationship to upstream

Derived from [SDGOODS/SDGOODS-ESP32S3](https://github.com/SDGOODS/SDGOODS-ESP32S3) (v1.0.49, commit `dae4676`) with `tools/new_app_project.py --no-trim` as a **single-app firmware**: it boots straight into the badge app, with no home screen, demos or launcher. Wi-Fi/BLE and the Chinese fonts are kept (the hotspot needs them). The platform layer (`components/`, `platform/`) is untouched; all changes live under `main/`.

What was added or changed:

- New `main/apps/ui_badge.c/.h`, `badge_httpd.c/.h`, `badge_store.c/.h`
- `main/CMakeLists.txt`: adds the three files to SRCS and `esp_http_server` / `fatfs` to REQUIRES
- `main/apps/apps_registry.c` registers E-Badge as the only app and **re-adds the power-key "one level back" hook** (`sdgoods_set_power_short_handler`) — derived projects don't get it by default, and without it one press of the power key exits the app *and* blanks the screen
- `ui_badge_close()` goes through `sdgoods_multi_app_exit_to_launcher()` in multi-app mode instead of spinning in place

---

## License and trademark

Platform and app layers are released under **Apache-2.0**: free for commercial and non-commercial use, modification and closed-source redistribution (see [LICENSE](LICENSE), [LICENSING.md](LICENSING.md)).

> [!IMPORTANT]
> The code license **does not cover trademarks**. The names and marks SDGOODS, 谷仓 and 谷仓次元屏 are not licensed (see [TRADEMARK.md](TRADEMARK.md)).

Third-party components and fonts are attributed in [NOTICE](NOTICE).

---

## Acknowledgements

- [LVGL](https://lvgl.io/) · [ESP-IDF](https://github.com/espressif/esp-idf) · [Noto Sans SC](https://github.com/notofonts/noto-cjk) · [Source Han Sans](https://github.com/adobe-fonts/source-han-sans) · [gifdec](https://github.com/lecram/gifdec)
- Upstream base project: [SDGOODS/SDGOODS-ESP32S3](https://github.com/SDGOODS/SDGOODS-ESP32S3) (© SDGOODS)