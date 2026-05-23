
#include "wifi_manager.h"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "nvs.h"
#include "nvs_flash.h"
#include <string.h>

#define TAG                   "wifi_mgr"
#define NVS_NS                "wifi"
#define AP_SSID               "MyDevice-Setup"
#define AP_PASS               "" // open AP — or set a password
#define MAX_RETRIES           5
#define RECONNECT_INTERVAL_US (10ULL * 1000 * 1000) // 10 seconds

typedef enum
{
    PHASE_STARTUP, // never connected yet — failure → reboot into portal
    PHASE_RUNTIME, // connected at least once — failure → retry indefinitely
} wifi_phase_t;

EventGroupHandle_t wifi_event_group;
static int retry_count = 0;
static wifi_phase_t s_phase = PHASE_STARTUP;
static esp_timer_handle_t s_reconnect_timer = NULL;

static void reconnect_timer_cb (void *arg)
{
    ESP_LOGI(TAG, "Attempting WiFi reconnect...");
    esp_wifi_connect();
}

static void event_handler (void *arg, esp_event_base_t base, int32_t id, void *data)
{
    if (base == WIFI_EVENT && id == WIFI_EVENT_STA_START)
    {
        esp_wifi_connect();
    }
    else if (base == WIFI_EVENT && id == WIFI_EVENT_STA_DISCONNECTED)
    {
        if (s_phase == PHASE_STARTUP)
        {
            if (retry_count < MAX_RETRIES)
            {
                retry_count++;
                ESP_LOGI(TAG, "Retrying connection (%d/%d)", retry_count, MAX_RETRIES);
                esp_wifi_connect();
            }
            else
            {
                ESP_LOGE(TAG, "Failed to connect after %d attempts", MAX_RETRIES);
                xEventGroupSetBits(wifi_event_group, WIFI_FAIL_BIT);
            }
        }
        else
        {
            // runtime drop — schedule a reconnect attempt, avoid double-scheduling
            xEventGroupClearBits(wifi_event_group, WIFI_CONNECTED_BIT);
            ESP_LOGW(TAG, "WiFi lost, reconnecting in %llu s", RECONNECT_INTERVAL_US / 1000000ULL);
            if (!esp_timer_is_active(s_reconnect_timer))
            {
                esp_timer_start_once(s_reconnect_timer, RECONNECT_INTERVAL_US);
            }
        }
    }
    else if (base == IP_EVENT && id == IP_EVENT_STA_GOT_IP)
    {
        ip_event_got_ip_t *event = (ip_event_got_ip_t *)data;
        ESP_LOGI(TAG, "Got IP: " IPSTR, IP2STR(&event->ip_info.ip));
        retry_count = 0;
        s_phase = PHASE_RUNTIME;
        esp_timer_stop(s_reconnect_timer);
        xEventGroupSetBits(wifi_event_group, WIFI_CONNECTED_BIT);
    }
}

void wifi_manager_init (void)
{
    wifi_event_group = xEventGroupCreate();
    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());

    esp_event_handler_register(WIFI_EVENT, ESP_EVENT_ANY_ID, event_handler, NULL);
    esp_event_handler_register(IP_EVENT, IP_EVENT_STA_GOT_IP, event_handler, NULL);

    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    ESP_ERROR_CHECK(esp_wifi_init(&cfg));

    const esp_timer_create_args_t timer_args = {
        .callback = reconnect_timer_cb,
        .name = "wifi_reconnect",
    };
    ESP_ERROR_CHECK(esp_timer_create(&timer_args, &s_reconnect_timer));
}

bool wifi_manager_has_credentials (void)
{
    nvs_handle_t h;
    esp_err_t ret = nvs_open(NVS_NS, NVS_READONLY, &h);
    if (ret != ESP_OK)
        return false;

    // check if both ssid and pass keys actually exist (not just if namespace exists)
    size_t ssid_len = 0, pass_len = 0;
    bool has = (nvs_get_str(h, "ssid", NULL, &ssid_len) == ESP_OK && ssid_len > 0) &&
               (nvs_get_str(h, "pass", NULL, &pass_len) == ESP_OK && pass_len > 0);
    nvs_close(h);
    return has;
}

esp_err_t wifi_manager_save_credentials (const char *ssid, const char *pass)
{
    nvs_handle_t h;
    ESP_ERROR_CHECK(nvs_open(NVS_NS, NVS_READWRITE, &h));

    if (0 == strlen(ssid) || 0 == strlen(pass))
    {
        nvs_close(h);
        return ESP_ERR_INVALID_ARG;
    }

    nvs_set_str(h, "ssid", ssid);
    nvs_set_str(h, "pass", pass);
    esp_err_t ret = nvs_commit(h);
    nvs_close(h);
    return ret;
}

void wifi_manager_clear_credentials (void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK)
    {
        nvs_erase_all(h);
        nvs_commit(h);
        nvs_close(h);
    }
}

void wifi_manager_start_ap (void)
{
    esp_netif_create_default_wifi_ap();

    wifi_config_t ap_config = {
        .ap =
            {
                .ssid = AP_SSID,
                .ssid_len = strlen(AP_SSID),
                .password = AP_PASS,
                .max_connection = 4,
                .authmode = strlen(AP_PASS) ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN,
            },
    };
    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP, &ap_config));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_LOGI(TAG, "SoftAP started: %s (APSTA mode)", AP_SSID);
}

void wifi_manager_start_sta (void)
{
    nvs_handle_t h;
    char ssid[32] = {0}, pass[64] = {0};
    size_t ssid_len = sizeof(ssid), pass_len = sizeof(pass);

    nvs_open(NVS_NS, NVS_READONLY, &h);
    nvs_get_str(h, "ssid", ssid, &ssid_len);
    nvs_get_str(h, "pass", pass, &pass_len);
    nvs_close(h);

    /* APSTA: keep intercom AP up so the NodeMCU can always connect */
    esp_netif_create_default_wifi_ap();
    esp_netif_create_default_wifi_sta();

    /* Intercom AP — NodeMCU connects here; credentials must match firmware */
    wifi_config_t ap_cfg = {0};
    strlcpy((char *)ap_cfg.ap.ssid,     CONFIG_INTERCOM_AP_SSID, sizeof(ap_cfg.ap.ssid));
    strlcpy((char *)ap_cfg.ap.password, CONFIG_INTERCOM_AP_PASS, sizeof(ap_cfg.ap.password));
    ap_cfg.ap.ssid_len      = strlen(CONFIG_INTERCOM_AP_SSID);
    ap_cfg.ap.max_connection = 4;
    ap_cfg.ap.channel        = 6;
    ap_cfg.ap.authmode       = strlen(CONFIG_INTERCOM_AP_PASS) > 0
                                ? WIFI_AUTH_WPA2_PSK : WIFI_AUTH_OPEN;

    wifi_config_t sta_config = {0};
    strlcpy((char *)sta_config.sta.ssid,     ssid, sizeof(sta_config.sta.ssid));
    strlcpy((char *)sta_config.sta.password, pass, sizeof(sta_config.sta.password));

    ESP_ERROR_CHECK(esp_wifi_set_mode(WIFI_MODE_APSTA));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_AP,  &ap_cfg));
    ESP_ERROR_CHECK(esp_wifi_set_config(WIFI_IF_STA, &sta_config));
    ESP_ERROR_CHECK(esp_wifi_start());
    ESP_LOGI(TAG, "APSTA started — intercom AP: %s, STA: %s", CONFIG_INTERCOM_AP_SSID, ssid);
}