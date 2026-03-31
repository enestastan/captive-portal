# CLAUDE.md

This file provides guidance to Claude Code (claude.ai/code) when working with code in this repository.

## Build & Flash

Requires ESP-IDF environment sourced first:

```bash
. $IDF_PATH/export.sh

idf.py build                          # Compile
idf.py -p /dev/ttyACM0 flash monitor  # Flash and open serial monitor
idf.py -p /dev/ttyACM0 monitor        # Monitor only
idf.py set-target esp32c6             # Change target chip
idf.py erase-flash                    # Erase all flash (forces portal mode on next boot)
idf.py menuconfig                     # Open sdkconfig UI
```

The project uses a DevContainer (`.devcontainer/`) with the ESP-IDF Docker image — use this if the host environment lacks IDF toolchain.

## Architecture

This firmware implements WiFi provisioning via a captive portal for ESP32-C6. On first boot (no NVS credentials), it enters portal mode; once credentials are saved and a connection succeeds, it enters normal mode.

### Boot flow

```
app_main()
  └─ NVS init → wifi_manager_has_credentials()?
       ├─ No  → wifi_manager_start_ap()
       │         dns_server_start()           ← hijacks all DNS to 192.168.4.1
       │         http_server_start_portal()   ← serves index.html + /api/scan + /api/connect
       │         [user submits credentials]
       │         wifi_manager_save_credentials() → connect → reboot
       │
       └─ Yes → wifi_manager_start_sta()      ← up to 5 retries
                  ├─ Success → http_server_start_main()  ← serves home.html + /api/status etc.
                  └─ Fail   → wifi_manager_clear_credentials() → reboot (back to portal)
```

### Components

- **`main/wifi/wifi_manager.c`** — AP/STA lifecycle and NVS credential storage (`wifi` namespace, keys `ssid`/`pass`). AP SSID is `MyDevice-Setup` (open network). Constants `AP_SSID`, `AP_PASS`, `MAX_RETRIES` are at the top of this file.

- **`main/dns/dns_server.c`** — Minimal UDP DNS server on port 53. Runs in its own FreeRTOS task. Answers **every** query with `192.168.4.1` to trigger captive portal detection on iOS, Android, Windows, and macOS.

- **`main/http/http_server.c`** — Two server modes sharing one file:
  - **Portal mode**: `GET /`, `GET /api/scan`, `POST /api/connect`, plus 404 catch-all redirect (triggers OS captive portal popups)
  - **Main mode**: `GET /`, `GET /api/status` (JSON with uptime/heap/temp/network/firmware), `POST /api/reboot`, `POST /api/reset-wifi`. Also initializes mDNS as `mydevice.local` and starts the temperature sensor.

- **`main/www/`** — HTML assets embedded into the firmware binary via `target_add_binary_data()` in `main/CMakeLists.txt`. `index.html` is the setup form; `home.html` is the status dashboard (dark-themed, auto-refreshes every 5s).

### Dependencies

Declared in `main/idf_component.yml`, locked in `dependencies.lock`:
- `espressif/cjson` (v1.7.19) — JSON for `/api/scan` and `/api/status`
- `espressif/mdns` (v1.11.0) — `mydevice.local` discovery in main mode

### Flash partition layout

Defined in `parittions.csv`:
- NVS at 0x9000 (24 KB) — where credentials are stored
- Factory app at 0x12000 (1500 KB)
- OTA slots `ota_0` / `ota_1` (1500 KB each) — OTA-capable layout

## Code style

`.clang-format` enforces LLVM style with 100-column limit. Run `clang-format` before committing.
