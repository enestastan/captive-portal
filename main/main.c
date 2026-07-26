#include "device_monitor.h"
#include "esp_log.h"
#include "esp_sntp.h"
#include "features/budget.h"
#include "features/builtins.h"
#include "features/timed_jobs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "http/http_server.h"
#include "intercom/intercom.h"
#include "mqtt/mqtt_broker.h"
#include "nvs_flash.h"
#include "telegram/telegram_bot.h"
#include "wifi/wifi_manager.h"

#define TAG "main"

static void sntp_sync_init (void)
{
    ESP_LOGI(TAG, "Starting SNTP time sync");
    esp_sntp_setoperatingmode(SNTP_OPMODE_POLL);
    esp_sntp_setservername(0, "pool.ntp.org");
    esp_sntp_init();

    setenv("TZ", CONFIG_TIMEZONE, 1);
    tzset();
}

void app_main (void)
{
    // init NVS
    // nvs_flash_erase();
    esp_err_t ret = nvs_flash_init();
    if (ret == ESP_ERR_NVS_NO_FREE_PAGES || ret == ESP_ERR_NVS_NEW_VERSION_FOUND)
    {
        nvs_flash_erase();
        nvs_flash_init();
    }

    wifi_manager_init();

    if (!wifi_manager_has_credentials())
    {
        // no credentials — start captive portal
        ESP_LOGI(TAG, "No credentials found, starting portal");
        wifi_manager_start_ap();
        http_server_start_portal();

        // wait here until STA connects (portal_api_handler_connect triggers this)
        xEventGroupWaitBits(wifi_event_group, WIFI_CONNECTED_BIT, false, true, portMAX_DELAY);
    }
    else
    {
        // credentials exist — connect directly
        ESP_LOGI(TAG, "Credentials found, connecting to network");
        wifi_manager_start_sta();

        EventBits_t bits = xEventGroupWaitBits(wifi_event_group,
                                               WIFI_CONNECTED_BIT | WIFI_FAIL_BIT,
                                               false,
                                               false,
                                               pdMS_TO_TICKS(15000));

        if (bits & WIFI_FAIL_BIT)
        {
            // connection failed — clear credentials, reboot into portal
            ESP_LOGW(TAG, "Connection failed, clearing credentials");
            wifi_manager_clear_credentials();
            esp_restart();
        }
    }

    // connected to home network — start main server
    http_server_stop();
    http_server_start_mydev();

    // sync real-time clock for timed jobs
    sntp_sync_init();

    // start Telegram bot and register features
    mqtt_broker_start();
    intercom_init();

    telegram_bot_init();
    builtins_init();
    intercom_cmds_init();
    timed_jobs_init();
    budget_init(); // after timed_jobs_init — it seeds the daily budget jobs
    telegram_bot_start();

    device_monitor_init();

    // mark app valid for OTA rollback safety
    // esp_ota_mark_app_valid_cancel_rollback();

    ESP_LOGI(TAG, "Device ready at http://mydevice.local");

    // your main application loop
    while (1)
    {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}
