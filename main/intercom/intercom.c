#include "intercom.h"
#include "cJSON.h"
#include "esp_log.h"
#include "esp_timer.h"
#include "mqtt/mqtt_broker.h"
#include "telegram/telegram_bot.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define TAG "intercom"

/* ── auto-open state ──────────────────────────────────────────────────────────
   When active, the ESP answers doorbell rings by repeatedly publishing
   intercom/open until the intercom device replies with an "open pressed for
   addr: <addr>" status (matched on addr), or AUTO_MAX_RETRIES is exhausted. */

#define AUTO_DEFAULT_MIN      60   /* window when /autoopendoor is sent without arg */
#define AUTO_MAX_RETRIES      10   /* give up after this many open attempts        */
#define AUTO_RETRY_MS         3000 /* interval between open attempts                */
#define AUTO_INITIAL_DELAY_MS 1500 /* settle time after ring before first open    */

static bool s_auto_active;               /* window enabled                          */
static int64_t s_auto_expiry_us;         /* esp_timer_get_time() at which it lapses  */
static volatile int s_pending_addr = -1; /* addr being answered, -1 = idle         */
static volatile int s_retries;           /* open attempts made for pending ring      */
static esp_timer_handle_t s_retry_timer;

/* Hook for a future allow-list: return true if this addr should be auto-answered. */
static bool auto_addr_allowed (int addr)
{
    (void)addr;
    return true;
}

/* ── auto-open retry engine ───────────────────────────────────────────────── */

/* esp_timer callback: fire one open attempt, then re-arm until acked/exhausted.
   Runs in the esp_timer task, not the broker task, so publishing here is safe. */
static void retry_timer_cb (void *arg)
{
    (void)arg;
    if (s_pending_addr < 0)
        return; /* acked or cancelled between arm and fire */

    if (s_retries >= AUTO_MAX_RETRIES)
    {
        char m[80];
        snprintf(m,
                 sizeof(m),
                 "Auto-open FAILED after %d tries (addr %d)",
                 s_retries,
                 s_pending_addr);
        telegram_bot_send_default(m);
        ESP_LOGW(TAG, "Auto-open gave up on addr %d", s_pending_addr);
        s_pending_addr = -1;
        return;
    }

    s_retries++;
    mqtt_broker_publish_local("intercom/open", "1", 1);
    ESP_LOGI(TAG, "Auto-open attempt %d/%d addr %d", s_retries, AUTO_MAX_RETRIES, s_pending_addr);
    esp_timer_start_once(s_retry_timer, (int64_t)AUTO_RETRY_MS * 1000);
}

/* Parse an intercom/status line. Returns the acked addr if it reports an open
   press, -1 if it's an open ack without a parseable addr, or -2 if not an ack. */
static int parse_open_ack_addr (const char *s)
{
    const char *p = strstr(s, "open pressed");
    if (!p)
        return -2;
    const char *a = strstr(p, "addr");
    if (!a)
        return -1;
    a += 4;
    while (*a == ':' || *a == ' ')
        a++;
    return atoi(a);
}

/* ── local MQTT callbacks ─────────────────────────────────────────────────── */

static void on_ring (const char *topic, const char *payload, int plen)
{
    (void)topic;
    const char *door = "unknown";
    int addr = -1;
    cJSON *j = cJSON_ParseWithLength(payload, plen);
    if (j)
    {
        cJSON *d = cJSON_GetObjectItem(j, "door");
        if (cJSON_IsString(d))
            door = d->valuestring;
        d = cJSON_GetObjectItem(j, "addr");
        if (cJSON_IsNumber(d))
            addr = d->valueint;
    }

    char msg[128];
    snprintf(msg, sizeof(msg), "Doorbell — Address: %d (%s door)", addr, door);
    telegram_bot_send_default(msg);
    ESP_LOGI(TAG, "Ring: %s door", door);
    if (j)
    {
        cJSON_Delete(j);
    }

    /* Auto-open: if the window is active and covers this addr, start answering.
       A new ring resets any in-flight sequence (single pending slot). */
    if (s_auto_active && esp_timer_get_time() < s_auto_expiry_us && auto_addr_allowed(addr))
    {
        esp_timer_stop(s_retry_timer);
        s_pending_addr = addr;
        s_retries = 0;
        char am[64];
        snprintf(am, sizeof(am), "Auto-opening addr %d…", addr);
        telegram_bot_send_default(am);
        esp_timer_start_once(s_retry_timer, (int64_t)AUTO_INITIAL_DELAY_MS * 1000);
    }
}

static void on_status (const char *topic, const char *payload, int plen)
{
    (void)topic;
    (void)plen;
    /* payload is NUL-terminated by route_publish, so use it as a C string. */
    ESP_LOGI(TAG, "Intercom status: %s", payload);
    telegram_bot_send_default(payload);

    /* Stop the auto-open retry loop once the device confirms the open press.
       Match on addr; accept an addr-less ack as a fallback. */
    if (s_pending_addr >= 0)
    {
        int ack = parse_open_ack_addr(payload);
        if (ack != -2 && (ack < 0 || ack == s_pending_addr))
        {
            esp_timer_stop(s_retry_timer);
            ESP_LOGI(TAG, "Auto-open confirmed for addr %d", s_pending_addr);
            s_pending_addr = -1;
        }
    }
}

/* ── Telegram command handlers ────────────────────────────────────────────── */

static void cmd_door_open (int64_t chat_id, const char *args)
{
    (void)args;
    mqtt_broker_publish_local("intercom/open", "1", 1);
    ESP_LOGI(TAG, "Door open triggered");
}

static void cmd_history (int64_t chat_id, const char *args)
{
    /* args: "building" or "garden" (default: building) */
    mqtt_broker_publish_local("intercom/history", "1", 1);
}

static void cmd_mode (int64_t chat_id, const char *args)
{
    const char *mode = (args && args[0]) ? args : "me";
    mqtt_broker_publish_local("intercom/mode", mode, strlen(mode));
}

static void cmd_auto_open (int64_t chat_id, const char *args)
{
    (void)chat_id;
    int minutes = (args && args[0]) ? atoi(args) : AUTO_DEFAULT_MIN;

    if (minutes <= 0)
    {
        s_auto_active = false;
        esp_timer_stop(s_retry_timer);
        s_pending_addr = -1;
        telegram_bot_send_default("Auto-open OFF");
        ESP_LOGI(TAG, "Auto-open disabled");
        return;
    }

    s_auto_expiry_us = esp_timer_get_time() + (int64_t)minutes * 60 * 1000000LL;
    s_auto_active = true;
    char m[64];
    snprintf(m, sizeof(m), "Auto-open ON for %d min", minutes);
    telegram_bot_send_default(m);
    ESP_LOGI(TAG, "Auto-open enabled for %d min", minutes);
}

static void cmd_reset (int64_t chat_id, const char *args)
{
    (void)args;
    mqtt_broker_publish_local("intercom/reset", "1", 1);
    ESP_LOGI(TAG, "Intercom reset triggered");
}

/* /testring <addr> [building|garden] — publish a fake ring for testing. */
static void cmd_test_ring (int64_t chat_id, const char *args)
{
    (void)chat_id;
    int addr = 0;
    char door[16] = "building";
    if (args)
        sscanf(args, "%d %15s", &addr, door);
    if (strcmp(door, "building") != 0 && strcmp(door, "garden") != 0)
    {
        telegram_bot_send_default("Usage: /testring <addr> [building|garden]");
        return;
    }

    char payload[64];
    int n = snprintf(payload, sizeof(payload), "{\"addr\":%d,\"door\":\"%s\"}", addr, door);
    mqtt_broker_publish_local("intercom/ring", payload, n);
    ESP_LOGI(TAG, "Test ring: addr %d %s door", addr, door);
}

/* ── public API ───────────────────────────────────────────────────────────── */

void intercom_init (void)
{
    mqtt_broker_subscribe_local("intercom/ring", on_ring);
    mqtt_broker_subscribe_local("intercom/status", on_status);

    const esp_timer_create_args_t targs = {.callback = retry_timer_cb, .name = "ic_retry"};
    ESP_ERROR_CHECK(esp_timer_create(&targs, &s_retry_timer));

    ESP_LOGI(TAG, "Intercom initialized");
}

void intercom_cmds_init (void)
{
    telegram_bot_register_command("/opendoor", "Trigger door open", cmd_door_open);
    telegram_bot_register_command("/history", "Show buffer history", cmd_history);
    telegram_bot_register_command("/mode", "Set intercom mode: me, all", cmd_mode);
    telegram_bot_register_command("/resetintercom", "Reboot the intercom controller", cmd_reset);
    telegram_bot_register_command("/autoopendoor",
                                  "Auto-open rings for N min (default 60, 0=off)",
                                  cmd_auto_open);
    telegram_bot_register_command("/testring",
                                  "Simulate a ring: <addr> [building|garden]",
                                  cmd_test_ring);
    ESP_LOGI(TAG, "Intercom commands registered");
}
