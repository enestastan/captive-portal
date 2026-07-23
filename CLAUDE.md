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
idf.py menuconfig                     # Open sdkconfig UI (configures bot token, chat ID, timezone, intercom AP)
```

The project uses a DevContainer (`.devcontainer/`) with the ESP-IDF Docker image — use this if the host environment lacks IDF toolchain.

## Architecture

This firmware implements WiFi provisioning via a captive portal for ESP32-C6. On first boot (no NVS credentials), it enters portal mode; once credentials are saved and a connection succeeds, it enters normal mode with a Telegram bot for remote control.

### Boot flow

```
app_main()
  └─ NVS init → wifi_manager_has_credentials()?
       ├─ No  → wifi_manager_start_ap()
       │         dns_server_start()              ← hijacks all DNS to 192.168.4.1
       │         http_server_start_portal()      ← serves index.html + /api/scan + /api/connect
       │         [user submits credentials]
       │         wifi_manager_save_credentials() → connect → reboot
       │
       └─ Yes → wifi_manager_start_sta()         ← connects to home router
                  ├─ Fail → wifi_manager_clear_credentials() → reboot (back to portal)
                  └─ Success →
                       http_server_start_mydev() ← home.html + /api/status etc.
                       sntp_sync_init()
                       mqtt_broker_start()        ← MQTT broker on port 1883
                       intercom_init()            ← subscribes to intercom/* MQTT topics
                       telegram_bot_init()
                       builtins_init()            ← /help /status /reboot /resetwifi
                       intercom_cmds_init()       ← /opendoor /history /mode
                       timed_jobs_init()          ← /addjob /listjobs /deletejob /runjob
                       telegram_bot_start()       ← starts long-polling FreeRTOS task
```

### Components

- **`main/wifi/wifi_manager.c`** — AP/STA lifecycle and NVS credential storage (`wifi` namespace, keys `ssid`/`pass`). `wifi_manager_start_ap()` brings up the provisioning AP (`MyDevice-Setup`) only while no credentials exist; once provisioned, `wifi_manager_start_sta()` runs the device in **pure STA mode** (no runtime AP — the intercom NodeMCU joins the home WiFi directly and finds the broker via mDNS). Constants `AP_SSID`, `AP_PASS`, `MAX_RETRIES` are at the top of this file.

- **`main/dns/dns_server.c`** — Minimal UDP DNS server on port 53. Runs in its own FreeRTOS task. Answers **every** query with `192.168.4.1` to trigger captive portal detection on iOS, Android, Windows, and macOS.

- **`main/http/http_server.c`** — Two server modes sharing one file:
  - **Portal mode**: `GET /`, `GET /api/scan`, `POST /api/connect`, plus 404 catch-all redirect (triggers OS captive portal popups)
  - **Main mode**: `GET /`, `GET /api/status` (JSON with uptime/heap/temp/network/firmware), `POST /api/reboot`, `POST /api/reset-wifi`. Also initializes mDNS as `mydevice.local` (advertising `_http._tcp` on 80 and `_mqtt._tcp` on 1883 so the NodeMCU can discover the broker) and starts the temperature sensor.

- **`main/www/`** — HTML assets embedded into the firmware binary via `target_add_binary_data()` in `main/CMakeLists.txt`. `index.html` is the setup form; `home.html` is the status dashboard (dark-themed, auto-refreshes every 5s).

- **`main/mqtt/mqtt_broker.c`** — Minimal MQTT 3.1.1 broker on port 1883. Supports CONNECT, PUBLISH (QoS 0), SUBSCRIBE, PINGREQ, DISCONNECT. Max 8 TCP clients, 48 total subscriptions, 8 local (firmware-side) subscriptions. The intercom NodeMCU connects here. Public API: `mqtt_broker_start()`, `mqtt_broker_publish_local(topic, payload, plen)`, `mqtt_broker_subscribe_local(topic, cb)`.

- **`main/intercom/intercom.c`** — Intercom controller integration over MQTT. Subscribes to `intercom/ring` (sends Telegram doorbell alert with door name) and `intercom/status` (forwards status text to Telegram). Registers Telegram commands:
  - `/opendoor` — publishes `intercom/open` → `"1"`
  - `/history` — publishes `intercom/history` → `"1"`
  - `/mode` — publishes `intercom/mode` → `"1"`
  - `/resetintercom` — publishes `intercom/reset` → `"1"` (reboots the NodeMCU)
  - `/autoopendoor [minutes]` — auto-answers doorbell rings for a window (default 60 min; `0` cancels). While active, an `intercom/ring` triggers a retry loop that republishes `intercom/open` (after a ~1.5 s settle, then every 3 s, up to 10 tries) until `intercom/status` reports `open pressed for addr: <addr>` matching the ringing address. Retries run on an `esp_timer` (non-blocking); gives up with a Telegram alert after max tries. An `auto_addr_allowed()` stub is in place for a future per-address allow-list.

- **`main/telegram/telegram_bot.c`** — Telegram Bot API client using long-polling (`getUpdates`). Single authorized chat ID from `CONFIG_TELEGRAM_CHAT_ID`. Update offset persisted in NVS (`telegram` namespace, key `offset`) to survive reboots. Public API:
  - `telegram_bot_init()` — must call before registering commands
  - `telegram_bot_register_command(cmd, desc, handler)` — registers a slash command (max 32)
  - `telegram_bot_start()` — spawns `tg_poll` FreeRTOS task (10 KB stack)
  - `telegram_bot_send_message(chat_id, text)` — send to specific chat
  - `telegram_bot_send_default(text)` — send to configured chat ID
  - `telegram_bot_dispatch(command_line)` — fire a command internally (used by timed jobs)
  - `telegram_bot_get_commands(out)` — read-only access to command table (used by `/help`)

- **`main/features/builtins.c`** — Core device commands registered at startup:
  - `/help` — lists all registered commands with descriptions
  - `/status` — uptime, free heap, WiFi SSID/RSSI, IP, time, firmware version
  - `/reboot` — sends confirmation then calls `esp_restart()`
  - `/resetwifi` — clears NVS credentials and reboots into portal mode

- **`main/features/timed_jobs.c`** — Cron-like scheduler persisted in NVS (`jobs` namespace). Checks every 30 s; fires missed jobs via `telegram_bot_dispatch()`. Day bitmask: bit0=Mon…bit6=Sun. Max 16 jobs. Commands:
  - `/addjob HH:MM [days] /command` — schedule a command (days: `Mon,Fri` or `*` for daily)
  - `/listjobs` — show all scheduled jobs with IDs
  - `/deletejob <id>` — remove a job by ID
  - `/runjob <id>` — execute a job immediately

### Kconfig options (`idf.py menuconfig`)

Under **Telegram Bot**:
- `CONFIG_TELEGRAM_BOT_TOKEN` — token from @BotFather (empty disables the bot)
- `CONFIG_TELEGRAM_CHAT_ID` — only messages from this chat ID are processed
- `CONFIG_TELEGRAM_POLL_TIMEOUT` — long-poll timeout in seconds (default 30, range 5–60)
- `CONFIG_TIMEZONE` — POSIX timezone string (e.g. `TRT-3`, `CET-1CEST`, `UTC-0`)

### Dependencies

Declared in `main/idf_component.yml`, locked in `dependencies.lock`:
- `espressif/cjson` (v1.7.19) — JSON for `/api/scan`, `/api/status`, and Telegram API calls
- `espressif/mdns` (v1.11.0) — `mydevice.local` discovery in main mode

### Flash partition layout

Defined in `parittions.csv`:
- NVS at 0x9000 (24 KB) — credentials, Telegram offset, timed jobs
- Factory app at 0x12000 (1500 KB)
- OTA slots `ota_0` / `ota_1` (1500 KB each) — OTA-capable layout

## Code style

`.clang-format` enforces LLVM style with 100-column limit. Run `clang-format` before committing.
