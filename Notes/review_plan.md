# Code Review: Hardcoded Parts, Modularization, Safety Issues

## 1. Hardcoded Constants

| Constant | File | Location | Notes |
|---|---|---|---|
| `"MyDevice-Setup"` (AP_SSID) | `wifi_manager.c` | top-of-file #define | Move to `Kconfig.projbuild` |
| `""` (AP_PASS) | `wifi_manager.c` | top-of-file #define | Move to `Kconfig.projbuild` |
| `5` (MAX_RETRIES) | `wifi_manager.c` | top-of-file #define | Move to `Kconfig.projbuild` |
| `"wifi"` (NVS namespace) | `wifi_manager.c` | top-of-file #define | Fine as-is |
| `"192.168.4.1"` (AP gateway IP) | `http_server.c` | lines 51, 62 | Duplicated — single `#define` |
| `8` (max_uri_handlers) | `http_server.c` | `httpd_config_t` init | Magic number, name it |
| `"mydevice"` (mDNS hostname) | `http_server.c` | inside function | Move to top-of-file define or Kconfig |
| `53` (DNS port) | `dns_server.c` | top-of-file #define | Fine |
| `4096` (DNS task stack) | `dns_server.c` | `xTaskCreate` call | Should be a named define |
| `15000` (STA wait timeout ms) | `main.c` | `xEventGroupWaitBits` | Should be a named define |

**Kconfig opportunity:** `AP_SSID`, `AP_PASS`, `MAX_RETRIES`, mDNS hostname can be moved to a `Kconfig.projbuild` — configurable via `idf.py menuconfig` without touching source files.

---

## 2. Modularization Issues

### `http_server.c` does too many things
- Serves two completely different HTTP servers (portal mode vs. main mode)
- Reads hardware sensors (temperature)
- Initializes mDNS
- Orchestrates WiFi state transitions (calls `esp_wifi_stop()`, `wifi_manager_start_sta()`)
- Builds system status JSON

**Recommendation:** Extract mDNS init into `wifi_manager.c` or a dedicated `mdns_manager.c`. Sensor read + JSON build → `system_info.c`.

### Boot orchestration duplicated across `main.c` and `http_server.c`
- `main.c` starts portal mode and waits for connection
- `http_server.c` portal handler itself calls `esp_wifi_stop()` then `wifi_manager_start_sta()` — same transition logic in two places

### `wifi_manager` leaks its event group as an `extern` global
- `EventGroupHandle_t wifi_event_group` used directly in `main.c`
- Better hidden behind a `wifi_manager_wait_connected(timeout_ms)` API

---

## 3. Safety Issues

### CRITICAL

**[C1] NULL dereference on malformed JSON** — `http_server.c` ~line 119
```c
cJSON *root = cJSON_Parse(buf);                   // can return NULL
cJSON *ssid = cJSON_GetObjectItem(root, "ssid");  // UB/crash if root == NULL
```
Any POST to `/api/connect` with invalid JSON (empty body, binary garbage) crashes the device.
**Fix:** `if (!root) return ESP_FAIL;` before calling `cJSON_GetObjectItem`.

**[C2] NULL dereference on OTA partition** — `http_server.c` ~line 253
```c
const esp_partition_t *partition = esp_ota_get_running_partition();
snprintf(..., partition->label, ...);  // SEGFAULT if partition == NULL
```
`esp_ota_get_running_partition()` returns NULL if the partition table doesn't match the running image.
**Fix:** null-check `partition` before accessing `->label`.

### HIGH

**[H1] NVS handle used after failed open** — `wifi_manager.c` ~line 132
```c
nvs_open(NVS_NS, NVS_READONLY, &h);   // return value ignored
nvs_get_str(h, "ssid", ssid, &len);   // h may be invalid
nvs_close(h);                          // closing invalid handle → UB
```
**Fix:** check return of `nvs_open`, bail out on error.

**[H2] recv buffer null-termination is fragile** — `http_server.c` ~line 114
```c
char buf[256] = {0};
int len = httpd_req_recv(req, buf, sizeof(buf) - 1);
cJSON_Parse(buf);  // relies on zero-init guaranteeing a null at end
```
Zero-init covers this now, but it's one refactor away from being unsafe.
**Fix:** explicit `buf[len] = '\0';` after recv.

**[H3] Silent credential save failure** — `wifi_manager.c` ~lines 88-89
```c
nvs_set_str(h, "ssid", ssid);  // return ignored
nvs_set_str(h, "pass", pass);  // return ignored
nvs_commit(h);                  // return ignored
```
If NVS is full or flash is degraded, credentials silently fail. Device reboots into portal again with no indication of why.
**Fix:** check return values, log errors, propagate failure to caller.

### MEDIUM

**[M1] DNS label parser missing per-iteration bounds check** — `dns_server.c` ~lines 19-37
```c
off += label_len + 1;  // no bounds check before increment
```
Crafted `label_len` near 255 at end of buffer pushes `off` past buffer end before `while` re-evaluates. Caller's `q_end + 16 > BUF_SIZE` check catches most cases but per-iteration check is absent.
**Fix:** `if (off + label_len + 1 > len) return -1;` inside loop.

**[M2] Race between `dns_server_stop()` and `dns_task`** — `dns_server.c`
- `s_sock = -1` assignment not atomic with the task's `recvfrom(s_sock, ...)` check
- Low probability on single-core ESP32-C6 but architecturally unsound

**[M3] `portMAX_DELAY` in main.c ~line 32**
- `WIFI_FAIL_BIT` is set after MAX_RETRIES so it does unblock eventually — but the intent isn't obvious and a bug in the event handler would cause infinite hang

### LOW

**[L1] WiFi torn down inside HTTP handler before response flushes** — `http_server.c` ~line 138
- `vTaskDelay(500ms)` then `esp_wifi_stop()` in the HTTP handler context
- TCP buffers may not drain before WiFi stack is gone
- Safer: post a message to a queue, let `main.c` perform the transition

**[L2] `retry_count` global not reset between STA start calls** — `wifi_manager.c` line 18
- Not an issue in current single-flow design, but fragile if `wifi_manager_start_sta()` is ever called more than once per boot

---

## 4. Summary Table

| ID | Severity | File | Issue |
|---|---|---|---|
| C1 | CRITICAL | http_server.c:~119 | cJSON NULL deref on bad POST body |
| C2 | CRITICAL | http_server.c:~253 | OTA partition NULL deref |
| H1 | HIGH | wifi_manager.c:~132 | NVS open unchecked → invalid handle |
| H2 | HIGH | http_server.c:~114 | recv buffer null-termination fragile |
| H3 | HIGH | wifi_manager.c:~88 | NVS write errors silently ignored |
| M1 | MEDIUM | dns_server.c:19-37 | DNS label parser missing bounds check |
| M2 | MEDIUM | dns_server.c | dns_server_stop/dns_task race on socket fd |
| M3 | MEDIUM | main.c:~32 | portMAX_DELAY wait (fragile if FAIL_BIT never set) |
| L1 | LOW | http_server.c:~138 | WiFi stop inside HTTP handler before response flushes |
| L2 | LOW | wifi_manager.c:18 | retry_count not reset between STA start calls |
