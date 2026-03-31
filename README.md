# ESP32 Captive Portal

A WiFi provisioning firmware for ESP32 using a captive portal. On first boot, the device starts a setup access point with a DNS hijack server so the configuration page automatically pops up on any connected phone or laptop. After credentials are saved, the device reboots into STA mode and serves a status dashboard reachable at `http://mydevice.local`.

## How it works


```
Boot
 │
 ├─ No credentials in NVS ──► Start AP "MyDevice-Setup" (APSTA mode)
 │                             Start DNS hijack server (port 53)
 │                             Start captive portal HTTP server
 │                                 /              → setup page (index.html)
 │                                 /api/scan      → WiFi scan results (JSON)
 │                                 /api/connect   → save credentials & connect
 │                                 404 catch-all  → redirect to /
 │                             User selects network, enters password
 │                             Device saves credentials to NVS, connects
 │
 └─ Credentials found ───────► Connect to saved network (STA mode)
                                On success: start main HTTP server
                                    /            → dashboard (home.html)
                                    /api/status  → JSON device status
                                    /api/reboot  → reboot device
                                    /api/reset-wifi → clear credentials & reboot
                                On failure (5 retries): clear credentials & reboot
```

### Captive portal auto-popup

When a client joins the `MyDevice-Setup` AP, its OS sends a DNS query for a known probe hostname (`captive.apple.com`, `connectivitycheck.gstatic.com`, etc.). The DNS server answers every query with `192.168.4.1`, redirecting all HTTP traffic to the portal. The HTTP server's 404 handler redirects any unrecognised probe path to the root page, triggering the captive portal notification on iOS, Android, Windows, and macOS.

## Project structure

```
main/
├── main.c                  # App entry point, boot flow
├── wifi/
│   ├── wifi_manager.h
│   └── wifi_manager.c      # AP/STA lifecycle, NVS credential storage
├── http/
│   ├── http_server.h
│   └── http_server.c       # Portal + main HTTP server, API handlers
├── dns/
│   ├── dns_server.h
│   └── dns_server.c        # UDP DNS hijack server
└── www/
    ├── index.html          # Captive portal setup page
    └── home.html           # Main dashboard page
```

## Requirements

- [ESP-IDF](https://github.com/espressif/esp-idf) v5.x
- Target: ESP32-C6 (adjustable via `idf.py set-target`)

## Build & flash

```bash
# Set up ESP-IDF environment
. $IDF_PATH/export.sh

# Configure target if needed (default: esp32c6)
idf.py set-target esp32c6

# Build
idf.py build

# Flash and monitor
idf.py -p /dev/ttyACM0 flash monitor
```

## Configuration

| Constant | File | Default | Description |
|---|---|---|---|
| `AP_SSID` | `wifi_manager.c` | `MyDevice-Setup` | Setup AP network name |
| `AP_PASS` | `wifi_manager.c` | *(empty)* | Setup AP password (empty = open) |
| `MAX_RETRIES` | `wifi_manager.c` | `5` | STA reconnect attempts before fallback |
| mDNS hostname | `http_server.c` | `mydevice` | Reachable as `http://mydevice.local` |

## API reference

### Portal mode (`192.168.4.1`)

| Method | Path | Description |
|---|---|---|
| `GET` | `/` | Setup page |
| `GET` | `/api/scan` | Returns JSON array of nearby APs: `[{ssid, rssi, secure}]` |
| `POST` | `/api/connect` | Body: `{"ssid":"...","pass":"..."}` — saves credentials and connects |

### Main mode (`mydevice.local`)

| Method | Path | Description |
|---|---|---|
| `GET` | `/` | Dashboard page |
| `GET` | `/api/status` | JSON: uptime, heap, temperature, SSID, IP, MAC, RSSI, firmware version, partition, SHA256 |
| `POST` | `/api/reboot` | Reboots the device |
| `POST` | `/api/reset-wifi` | Clears saved credentials and reboots into portal |

## NVS storage

Credentials are stored in the `wifi` NVS namespace under the keys `ssid` and `pass`. To force a return to the portal, call `POST /api/reset-wifi` or erase flash with `idf.py erase-flash`.
