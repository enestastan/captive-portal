#include "intercom.h"
#include "cJSON.h"
#include "esp_log.h"
#include "mqtt/mqtt_broker.h"
#include "telegram/telegram_bot.h"
#include <stdio.h>
#include <string.h>

#define TAG "intercom"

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
        cJSON_Delete(j);
}

static void on_status (const char *topic, const char *payload, int plen)
{
    (void)topic;
    char *msg = malloc(plen + 1);
    memcpy(msg, payload, plen);
    msg[plen] = '\0';
    ESP_LOGI(TAG, "Intercom status: %s", msg);
    telegram_bot_send_default(msg);
    free(msg);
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

static void cmd_reset (int64_t chat_id, const char *args)
{
    (void)args;
    mqtt_broker_publish_local("intercom/reset", "1", 1);
    ESP_LOGI(TAG, "Intercom reset triggered");
}

/* ── public API ───────────────────────────────────────────────────────────── */

void intercom_init (void)
{
    mqtt_broker_subscribe_local("intercom/ring", on_ring);
    mqtt_broker_subscribe_local("intercom/status", on_status);
    ESP_LOGI(TAG, "Intercom initialized");
}

void intercom_cmds_init (void)
{
    telegram_bot_register_command("/opendoor", "Trigger door open", cmd_door_open);
    telegram_bot_register_command("/history", "Show buffer history", cmd_history);
    telegram_bot_register_command("/mode", "Set intercom mode: me, all", cmd_mode);
    telegram_bot_register_command("/resetintercom", "Reboot the intercom controller", cmd_reset);
    ESP_LOGI(TAG, "Intercom commands registered");
}