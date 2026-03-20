#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"
#include "freertos/task.h"
#include "http/http_server.h"
#include "nvs_flash.h"
#include "wifi/wifi_manager.h"

#define TAG "main"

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

        // wait here until STA connects (portal_connect_handler triggers this)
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
    http_server_start_main();

    // mark app valid for OTA rollback safety
    // esp_ota_mark_app_valid_cancel_rollback();

    ESP_LOGI(TAG, "Device ready at http://mydevice.local");

    // your main application loop
    while (1)
    {
        vTaskDelay(pdMS_TO_TICKS(1000));
    }
}