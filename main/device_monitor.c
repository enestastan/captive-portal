/*
 * Device monitor — tracks MQTT client connections via the broker lifecycle callback.
 *
 * Alert logic:
 *   MQTT disconnect  →  "🔴 <client_id> offline"
 *   MQTT reconnect   →  "🟢 <client_id> reconnected"  (only if alert_sent was set)
 */

#include "device_monitor.h"
#include "mqtt/mqtt_broker.h"
#include "telegram/telegram_bot.h"

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include <string.h>

#define TAG         "device_monitor"
#define MAX_DEVICES 8

typedef struct
{
    char client_id[32];
    bool ever_connected; /* suppresses alerts before first connection */
    bool alert_sent;     /* prevents duplicates; gates recovery message */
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
        if (s_devices[i].ever_connected && strcmp(s_devices[i].client_id, client_id) == 0)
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
        if (!s_devices[i].ever_connected)
        {
            strlcpy(s_devices[i].client_id, client_id, sizeof(s_devices[i].client_id));
            return &s_devices[i];
        }
    }
    return NULL; /* table full */
}

/* ── MQTT client event callback ──────────────────────────────────────────── */

static void on_mqtt_event (const char *client_id, bool connected)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);

    if (connected)
    {
        dm_device_t *dev = find_or_create(client_id);
        if (!dev)
        {
            xSemaphoreGive(s_lock);
            ESP_LOGW(TAG, "Device table full, ignoring '%s'", client_id);
            return;
        }

        bool send_recovery = dev->ever_connected && dev->alert_sent;
        dev->ever_connected = true;
        dev->alert_sent = false;

        xSemaphoreGive(s_lock);

        ESP_LOGI(TAG, "'%s' connected", client_id);
        if (send_recovery)
        {
            char msg[128];
            snprintf(msg, sizeof(msg), "🟢 %s reconnected", client_id);
            enqueue_alert(msg);
        }
    }
    else
    {
        dm_device_t *dev = find_by_id(client_id);
        if (dev && dev->ever_connected && !dev->alert_sent)
        {
            dev->alert_sent = true;
            char msg[128];
            snprintf(msg, sizeof(msg), "🔴 %s offline", client_id);
            xSemaphoreGive(s_lock);
            enqueue_alert(msg);
        }
        else
        {
            xSemaphoreGive(s_lock);
        }

        ESP_LOGI(TAG, "'%s' disconnected", client_id);
    }
}

/* ── public API ──────────────────────────────────────────────────────────── */

void device_monitor_init (void)
{
    s_lock = xSemaphoreCreateMutex();
    memset(s_devices, 0, sizeof(s_devices));
    s_alert_queue = xQueueCreate(8, sizeof(dm_alert_t));
    xTaskCreate(alert_task, "dm_alert", 8192, NULL, 4, NULL);

    mqtt_broker_set_client_event_cb(on_mqtt_event);

    ESP_LOGI(TAG, "Device monitor initialized (max %d devices)", MAX_DEVICES);
}
