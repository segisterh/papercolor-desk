# papercolor-desk

Offline-first personal status board firmware for **M5Stack PaperColor** (ESP32-S3, 4.0" E Ink Spectra 6). Displays `Today` (tasks, date, indoor/outdoor temperature, weather icon), `Journal`, `Project`, and a color `Cover` page with on-demand LAN synchronization and hard power-off image retention.

> Note: This firmware targets M5Stack PaperColor and depends on M5Stack board libraries (`M5Unified`, `M5GFX`, `M5PM1`).

## Repository Layout

| Path | Description |
| :--- | :--- |
| `firmware/firmware.ino` | Top-level startup sequence, NVS snapshot/cache management, non-blocking page queue, idle power-off |
| `firmware/firmware_config.h` | Pin constants, page order, timeouts, size limits, NVS structs, compile-time debug flags |
| `firmware/board_data.h/.cpp` | Data models (`PagesData`), manifest/JSON schema validation, per-page diffing, `.tmp` persistence |
| `firmware/display_ui.h/.cpp` | 400×600 `M5Canvas` rendering, UTF-8 pixel-width line wrapping/truncation, `DrawTips` partial popup |
| `firmware/env_sensor.h/.cpp` | Abstract `I2cBus` layer + datasheet-based `SHT40` (CRC-8) and `RX8130CE` RTC drivers |
| `firmware/input_button.h/.cpp` | 10 ms debounced button state machine (`SingleClick`, `DoubleClick`, `LongPress`) |
| `firmware/power_pm1.h/.cpp` | `M5PM1` init, raw `uint8_t` `PWR_SRC (0x04)` read, `VBAT`/`WAKE_SRC` diagnostics, shutdown request |
| `firmware/sync_client.h/.cpp` | Wi-Fi STA, async overlapping SNTP, chunked LAN HTTP + streaming `SHA-256`, Open-Meteo HTTP/1.0, `WIFI_OFF` |
| `firmware/weather_icons.h` | 6 16×16 Spectra-6 weather icons (`uint16_t` RGB565 palette) |
| `firmware/network_config.example.h` | Template for local Wi-Fi, LAN URL, static IP/DNS, NTP, and weather coordinates |
| `firmware/data/` | Sample `manifest.json`, `status-board.json`, and `wallpaper.jpg` |
| `tools/dither_cover.py` | PC-side 6-color CIELAB cover dithering preprocessor (`<= 128 KiB`) |
| `tools/board_server.py` | Optional stdlib-only LAN web editor and atomic publisher (AI-assisted auxiliary tool) |

## Hardware Reference

| Subsystem | Interface | Pins / Addr | Notes |
| :--- | :--- | :--- | :--- |
| E Ink Spectra 6 (`ED2208`) | `SPI2_HOST` (4 MHz, shared) | `SCLK=15`, `MOSI=13`, `CS=44`, `DC=43`, `RST=12`, `BUSY=11` | 4-wire 8-bit SPI; buffers in PSRAM |
| microSD Slot | `SPI2_HOST` (shared) | `MISO=14`, `CS=47` | Unused; firmware runs on LittleFS |
| Internal I²C | `I2C_NUM_1` (100 kHz) | `SDA=3`, `SCL=2` | `M5PM1 (0x6E)`, `RX8130CE (0x32)`, `SHT40 (0x44)` |
| Buttons | GPIO (active-low) | Up=`10`, Down=`9`, Top=`1` (unused) | Power key via `M5PM1` (`3V3_L2` cut) |
| Port A (HY2.0-4P) | 3.3 V GPIO | `G4=4`, `G5=5` | Optional probe pins (`ENABLE_LA_PROBE=1`) |

## Build & Flash

### Tested Toolchain

- **IDE**: Arduino IDE `2.3.10`
- **Board Package**: `m5stack esp32` `3.3.10` (`esptool 5.3.0`)
- **Libraries**: `M5Unified 0.3.1`, `M5GFX 0.3.1`, `M5PM1 1.0.7`, `ArduinoJson 7.4.3`
- **Board Options**: Board = `M5PaperColor`, Partition Scheme = `Huge APP` (LittleFS = `896 KiB`), `USB Mode = Hardware CDC and JTAG`, `USB CDC On Boot = Enabled`, Serial = `115200`

### Local Configuration

Copy `firmware/network_config.example.h` to `firmware/network_config.h` (git-ignored) and set your credentials:

| Symbol | Purpose |
| :--- | :--- |
| `wifiSsid`, `wifiPassword` | 2.4 GHz Wi-Fi credentials |
| `baseUrl`, `manifestUrl` | LAN HTTP server base URL and manifest URL (e.g. `http://<LAN_IP>:8000/manifest.json`) |
| `useStaticIp`, `staticIp/Gateway/Subnet/Dns` | Optional static IPv4; `staticDns` is required for NTP/weather when enabled |
| `tzInfo`, `ntpServer1`, `ntpServer2` | POSIX timezone string (e.g. `CST-8`) and SNTP servers |
| `weatherEnabled`, `weatherLat`, `weatherLon` | Open-Meteo toggle and coordinates |

Open `firmware/firmware.ino` in Arduino IDE and upload.

## Controls & Runtime Reference

### Navigation (4-Page Cycle)

Page order: `1: Today (1/3)` ↔ `2: Journal (2/3)` ↔ `3: Project (3/3)` ↔ `4: Cover` (falls back to 3-page cycle if `/wallpaper.jpg` is missing).

| Action | Behavior |
| :--- | :--- |
| `SingleClick` (Up / Down) | `-1` / `+1` page |
| `DoubleClick` (Up / Down, 300 ms window) | `-2` / `+2` pages |
| `LongPress` (>= 600 ms on release) | Jump to `Cover` (idempotent if already on Cover) |
| Pressing during ~15 s refresh | Coalesced into `targetPage` without blocking `loop()`; committed when `!displayBusy()` |
| Power button single / double press | Hardware reset (triggers boot sync) / hardware power-off (`M5PM1` cuts `3V3_L2`) |

### Persistent Storage

- **LittleFS (`896 KiB`)**: `/status-board.json` (`<= 32 KiB`), `/wallpaper.jpg` (`<= 128 KiB`, checks `8 KiB` free reserve), temporary download files `*.tmp` (cleaned on mount and failure paths).
- **NVS (`Preferences` namespace `"paperColor"`)**:
  - `lastPage` (`int`, `1..4`, `0` on fallback)
  - `boardRev`, `boardEpoch`, `wallpaperRev`, `wallpaperEpoch` (`uint32_t`, written in order: `LittleFS.rename` → `*Rev` → `*Epoch`)
  - `hdrSnap` (`TodayHeaderSnapV2`, `magic=0x48445253, ver=2`) — skips `Today` redraw on boot if tasks and header are unchanged
  - `wthCache` (`WeatherCacheV1`, `magic=0x57544843, ver=1`) — reuses same-day weather offline while RTC is valid

### Limits, Timeouts & Compile Flags (`firmware_config.h`)

| Parameter | Value |
| :--- | :--- |
| Size limits | `manifest <= 4 KiB`, `statusBoard <= 32 KiB`, `wallpaper <= 128 KiB`, `weather <= 2048 B` |
| Timeouts | Wi-Fi `6 s`, HTTP connect/read/stall `3 s`, board total `8 s`, wallpaper total `15 s`, SNTP `1.5 s`, weather total `2.5 s` |
| Idle power-off | `10 min` on battery only (skipped while `displayBusy()`, on USB, or on I²C error) |
| Debug macros (default `0`) | `ENABLE_PERF_LOG`, `ENABLE_MEM_LOG`, `ENABLE_LA_PROBE` |

## Sync Contract & Publishing

### `manifest.json` (Strict Schema)

Every field is required; missing or out-of-range values reject the entire manifest:

```json
{
  "epoch": 1,
  "resources": {
    "statusBoard": { "revision": 1, "path": "/status-board.json", "size": 1024, "sha256": "<64-char lowercase hex>" },
    "wallpaper":   { "revision": 1, "path": "/wallpaper.jpg",      "size": 81163, "sha256": "<64-char lowercase hex>" }
  }
}
```

Update rule: download if local cache is missing, `epoch` changed, or `remoteRevision > installedRevision` within the same `epoch`. Payloads must be written before updating `manifest.json`.

### `status-board.json`

UTF-8 JSON object with three top-level arrays:

- `today`: `[{ "task": string, "done": bool }]`
- `project`: `[{ "title": string, "progress": "Todo"|"Doing"|"Checking"|"Done", "nextAction": string, "notes"?: string, "subTasks"?: [{ "task": string, "done": bool }] }]`
- `journal`: `[{ "catalogue": string, "text": string }]`

### Publishing Tools

```powershell
# Start LAN web editor & atomic publisher (default port 8000)
py tools/board_server.py --bind <HOST_LAN_IP> --port 8000

# Recompute manifest size/sha256 after replacing files manually
py tools/board_server.py --sync-manifest

# Bump epoch after resetting revisions
py tools/board_server.py --bump-epoch

# Pre-dither a cover image for Spectra 6 (<= 128 KiB)
py tools/dither_cover.py input.png firmware/data/wallpaper.jpg
```

## Notes & Known Limitations

- **Panel refresh (~15 s)**: Physical refresh of the Spectra 6 panel takes ~15 s even under partial updates, so pages use full refresh (`epd_fastest`) with per-page diffing and NVS header snapshots to skip unnecessary redraws; partial update is used only for `DrawTips` popups. Mid-refresh button presses are queued without blocking `loop()`.
- **Plaintext HTTP & unencrypted Flash**: LAN sync and Open-Meteo use plaintext HTTP with no authentication; Wi-Fi credentials reside in unencrypted Flash (Flash encryption / Secure Boot intentionally omitted to avoid irreversible eFuse burns on a development unit).
- **Manual double-press power-off**: Handled directly by `M5PM1` and bypasses firmware `displayBusy()` checks; wait for the ~15 s refresh to finish before manually powering off.
- **NVS page-turn writes**: Writes `lastPage` (4 B) on each completed page turn, relying on ESP-IDF NVS wear leveling across 4 KiB Flash pages.
- **Unverified boundaries**: Direct per-state current, PMIC low-voltage cutoff, pure-battery overnight OCV drop, `LittleFS.rename()` power-loss atomicity, and startup corrupt-cover fault-injection re-testing have not been verified (battery idle was run for >15 h without cutoff; hard power-off retention was checked for >16 h).

## License

MIT — see [LICENSE](LICENSE).
