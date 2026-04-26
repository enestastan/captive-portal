#include "builtins.h"
#include "telegram/telegram_bot.h"
#include "wifi/wifi_manager.h"

#include "esp_app_desc.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include <stdio.h>
#include <string.h>
#include <time.h>

#define TAG "builtins"

/* ── /help ────────────────────────────────────────────────────────────── */

static void cmd_help (int64_t chat_id, const char *args)
{
    const bot_command_t *cmds;
    int count = telegram_bot_get_commands(&cmds);

    char buf[1024];
    int off = snprintf(buf, sizeof(buf), "Available commands:\n\n");
    for (int i = 0; i < count && off < (int)sizeof(buf) - 80; i++)
    {
        off += snprintf(buf + off,
                        sizeof(buf) - off,
                        "%s — %s\n",
                        cmds[i].command,
                        cmds[i].description);
    }
    telegram_bot_send_message(chat_id, buf);
}

/* ── /status ──────────────────────────────────────────────────────────── */

static void cmd_status (int64_t chat_id, const char *args)
{
    int64_t up = esp_timer_get_time() / 1000000;
    uint32_t heap = esp_get_free_heap_size();

    char ssid[33] = "-";
    char ip[16] = "-";
    int rssi = 0;

    wifi_ap_record_t ap = {0};
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK)
    {
        strlcpy(ssid, (char *)ap.ssid, sizeof(ssid));
        rssi = ap.rssi;
    }

    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (netif)
    {
        esp_netif_ip_info_t info = {0};
        if (esp_netif_get_ip_info(netif, &info) == ESP_OK)
            snprintf(ip, sizeof(ip), IPSTR, IP2STR(&info.ip));
    }

    const esp_app_desc_t *desc = esp_app_get_description();

    time_t now;
    time(&now);
    struct tm t;
    localtime_r(&now, &t);
    char ts[32] = "not synced";
    if (t.tm_year + 1900 >= 2024)
        strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &t);

    char buf[512];
    snprintf(buf,
             sizeof(buf),
             "Device Status\n"
             "Uptime: %lldh %lldm %llds\n"
             "Free heap: %lu bytes\n"
             "WiFi: %s (%d dBm)\n"
             "IP: %s\n"
             "Time: %s\n"
             "Firmware: %s",
             up / 3600,
             (up % 3600) / 60,
             up % 60,
             (unsigned long)heap,
             ssid,
             rssi,
             ip,
             ts,
             desc->version);

    telegram_bot_send_message(chat_id, buf);
}

/* ── /reboot ──────────────────────────────────────────────────────────── */

static void cmd_reboot (int64_t chat_id, const char *args)
{
    telegram_bot_send_message(chat_id, "Rebooting...");
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
}

/* ── /resetwifi ───────────────────────────────────────────────────────── */

static void cmd_resetwifi (int64_t chat_id, const char *args)
{
    telegram_bot_send_message(chat_id, "Clearing WiFi credentials and rebooting...");
    wifi_manager_clear_credentials();
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
}

/* ── registration ─────────────────────────────────────────────────────── */

void builtins_init (void)
{
    telegram_bot_register_command("/help", "Show available commands", cmd_help);
    telegram_bot_register_command("/status",
                                  "Device status (uptime, heap, WiFi, time)",
                                  cmd_status);
    telegram_bot_register_command("/reboot", "Reboot the device", cmd_reboot);
    telegram_bot_register_command("/resetwifi", "Clear WiFi credentials and reboot", cmd_resetwifi);
    ESP_LOGI(TAG, "Built-in commands registered");
}
