/*
 * Device monitor — reports whether an MQTT client is present on the broker.
 *
 * Model: track a *count* of live broker connections per client_id, not raw
 * socket edges. "present" = count > 0. This is robust to reboots, where the
 * fresh connection bumps the count before the old (zombie) socket's delayed
 * disconnect arrives — so a stale disconnect can never flip a live device to
 * offline.
 *
 * Alerting:
 *   count 1 → 0   →  start a debounce timer; if still 0 after DEBOUNCE_OFFLINE_MS,
 *                    send "🔴 <id> offline". A brief flap (drop + quick reconnect)
 *                    cancels it, so reboots and momentary drops stay silent.
 *   count 0 → 1   →  cancel any pending offline; if an offline was already
 *                    reported, send "🟢 <id> online". The first-ever connection
 *                    is silent (no boot spam).
 */

#include "device_monitor.h"
#include "mqtt/mqtt_broker.h"
#include "telegram/telegram_bot.h"

#include "esp_log.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include <string.h>

#define TAG                 "device_monitor"
#define MAX_DEVICES         8
#define DEBOUNCE_OFFLINE_MS 15000 /* hold offline this long; cancel on reconnect */

typedef struct
{
    char client_id[32];
    bool in_use;            /* slot allocated to a client_id            */
    int conn_count;         /* live broker connections carrying this id */
    bool reported_offline;  /* an offline alert is currently outstanding */
    esp_timer_handle_t offline_timer;
} dm_device_t;

static dm_device_t s_devices[MAX_DEVICES];
static SemaphoreHandle_t s_lock;

/* ── alert queue — decouples Telegram HTTPS from the broker's client tasks ── */

typedef struct
{
    char text[128];
} dm_alert_t;

static QueueHandle_t s_alert_queue;

static void alert_task (void *arg)
{
    dm_alert_t alert;
    while (1)
    {
        if (xQueueReceive(s_alert_queue, &alert, portMAX_DELAY) == pdTRUE)
            telegram_bot_send_default(alert.text);
    }
}

static void enqueue_alert (const char *text)
{
    dm_alert_t alert;
    strlcpy(alert.text, text, sizeof(alert.text));
    xQueueSend(s_alert_queue, &alert, 0); /* non-blocking; drop if full */
}

/* ── registry helpers (call under s_lock) ────────────────────────────────── */

static dm_device_t *find_by_id (const char *client_id)
{
    for (int i = 0; i < MAX_DEVICES; i++)
        if (s_devices[i].in_use && strcmp(s_devices[i].client_id, client_id) == 0)
            return &s_devices[i];
    return NULL;
}

static dm_device_t *find_or_create (const char *client_id)
{
    dm_device_t *dev = find_by_id(client_id);
    if (dev)
        return dev;
    for (int i = 0; i < MAX_DEVICES; i++)
    {
        if (!s_devices[i].in_use)
        {
            strlcpy(s_devices[i].client_id, client_id, sizeof(s_devices[i].client_id));
            s_devices[i].in_use = true;
            s_devices[i].conn_count = 0;
            s_devices[i].reported_offline = false;
            return &s_devices[i];
        }
    }
    return NULL; /* table full */
}

/* ── debounced offline timer ──────────────────────────────────────────────── */

static void offline_timer_cb (void *arg)
{
    int idx = (int)(intptr_t)arg;
    char id[32] = {0};
    bool send = false;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    dm_device_t *dev = &s_devices[idx];
    /* re-check under lock: only fire if still down and not already reported */
    if (dev->in_use && dev->conn_count == 0 && !dev->reported_offline)
    {
        dev->reported_offline = true;
        strlcpy(id, dev->client_id, sizeof(id));
        send = true;
    }
    xSemaphoreGive(s_lock);

    if (send)
    {
        char msg[128];
        snprintf(msg, sizeof(msg), "🔴 %s offline", id);
        enqueue_alert(msg);
    }
}

/* ── MQTT client event callback ──────────────────────────────────────────── */

static void on_mqtt_event (const char *client_id, bool connected)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);

    dm_device_t *dev = find_or_create(client_id);
    if (!dev)
    {
        xSemaphoreGive(s_lock);
        ESP_LOGW(TAG, "Device table full, ignoring '%s'", client_id);
        return;
    }

    if (connected)
    {
        dev->conn_count++;
        int count = dev->conn_count;
        bool announce = false;
        if (count == 1) /* transitioned absent → present */
        {
            esp_timer_stop(dev->offline_timer); /* cancel pending offline (ok if idle) */
            announce = dev->reported_offline;
            dev->reported_offline = false;
        }
        xSemaphoreGive(s_lock);

        ESP_LOGI(TAG, "'%s' connected (%d live)", client_id, count);
        if (announce)
        {
            char msg[128];
            snprintf(msg, sizeof(msg), "🟢 %s online", client_id);
            enqueue_alert(msg);
        }
    }
    else
    {
        if (dev->conn_count > 0)
            dev->conn_count--;
        int count = dev->conn_count;
        if (count == 0) /* transitioned present → absent: debounce it */
        {
            esp_timer_stop(dev->offline_timer);
            esp_timer_start_once(dev->offline_timer, (uint64_t)DEBOUNCE_OFFLINE_MS * 1000);
        }
        xSemaphoreGive(s_lock);

        ESP_LOGI(TAG, "'%s' disconnected (%d live)", client_id, count);
    }
}

/* ── public API ──────────────────────────────────────────────────────────── */

void device_monitor_init (void)
{
    s_lock = xSemaphoreCreateMutex();
    memset(s_devices, 0, sizeof(s_devices));
    for (int i = 0; i < MAX_DEVICES; i++)
    {
        const esp_timer_create_args_t args = {
            .callback = offline_timer_cb,
            .arg = (void *)(intptr_t)i,
            .name = "dm_offline",
        };
        ESP_ERROR_CHECK(esp_timer_create(&args, &s_devices[i].offline_timer));
    }

    s_alert_queue = xQueueCreate(8, sizeof(dm_alert_t));
    xTaskCreate(alert_task, "dm_alert", 8192, NULL, 4, NULL);

    mqtt_broker_set_client_event_cb(on_mqtt_event);

    ESP_LOGI(TAG, "Device monitor initialized (max %d devices, %d ms offline debounce)",
             MAX_DEVICES, DEBOUNCE_OFFLINE_MS);
}
