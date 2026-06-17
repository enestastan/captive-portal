
#include "http_server.h"
#include "esp_idf_version.h" // esp_get_idf_version()
#include "cJSON.h"
#include "dns/dns_server.h"
#include "esp_app_desc.h" // esp_app_get_description()
#include "esp_err.h"
#include "esp_heap_caps.h" // esp_get_free_heap_size()
#include "esp_log.h"
#include "esp_ota_ops.h"   // esp_ota_get_running_partition()
#include "esp_partition.h" // esp_partition_t
#include "esp_timer.h"     // esp_timer_get_time()
#include "mdns.h"
#include "soc/soc_caps.h"
#include "wifi/wifi_manager.h"
#include <string.h>

#if SOC_TEMP_SENSOR_SUPPORTED
#include "driver/temperature_sensor.h" // temperature_sensor_*
#endif

#define TAG "http_srv"

// linker symbols for embedded HTML
extern const uint8_t index_html_start[] asm("_binary_index_html_start");
extern const uint8_t index_html_end[] asm("_binary_index_html_end");
extern const uint8_t home_html_start[] asm("_binary_home_html_start");
extern const uint8_t home_html_end[] asm("_binary_home_html_end");

static httpd_handle_t server = NULL;

#if SOC_TEMP_SENSOR_SUPPORTED
// temperature sensor handle — init once at startup, reuse across requests
static temperature_sensor_handle_t s_temp_sensor = NULL;
#endif

// --- captive portal handlers ---

static esp_err_t portal_api_handler_home (httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, (const char *)index_html_start, index_html_end - index_html_start);
    return ESP_OK;
}

// Android / iOS captive portal detection endpoints
// they probe these URLs — we redirect everything to our page
static esp_err_t portal_api_handler_redirect (httpd_req_t *req)
{
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

// Catch-all 404 handler: redirect any unrecognised path to the portal.
// This handles probe URLs from OSes we didn't explicitly register
// (e.g. /connecttest.txt, /success.txt, /library/test/success.html …)
static esp_err_t portal_api_handler_404 (httpd_req_t *req, httpd_err_code_t err)
{
    httpd_resp_set_status(req, "302 Found");
    httpd_resp_set_hdr(req, "Location", "http://192.168.4.1/");
    httpd_resp_send(req, NULL, 0);
    return ESP_OK;
}

static esp_err_t portal_api_handler_scan (httpd_req_t *req)
{
    // scan for nearby networks and return as JSON
    wifi_scan_config_t scan_cfg = {
        .scan_type = WIFI_SCAN_TYPE_ACTIVE,
        .scan_time.active =
            {
                .min = 1000,
                .max = 1300,
            },
    };
    esp_err_t status = esp_wifi_scan_start(&scan_cfg, true); // blocking scan
    if (ESP_OK != status)
    {
        ESP_LOGE(TAG, "WiFi scan failed: %s (0x%x)", esp_err_to_name(status), status);
        httpd_resp_set_type(req, "application/json");
        httpd_resp_sendstr(req, "{\"error\":\"scan failed\"}");
        return ESP_FAIL;
    }

    uint16_t count = 20;
    wifi_ap_record_t ap_records[20];
    esp_wifi_scan_get_ap_records(&count, ap_records);

    ESP_LOGI(TAG, "%d AP found!", count);

    cJSON *root = cJSON_CreateArray();
    for (int i = 0; i < count; i++)
    {
        ESP_LOGI(TAG, "AP ssid: %s", (char *)ap_records[i].ssid);
        cJSON *ap = cJSON_CreateObject();
        cJSON_AddStringToObject(ap, "ssid", (char *)ap_records[i].ssid);
        cJSON_AddNumberToObject(ap, "rssi", ap_records[i].rssi);
        cJSON_AddBoolToObject(ap, "secure", ap_records[i].authmode != WIFI_AUTH_OPEN);
        cJSON_AddItemToArray(root, ap);
    }

    char *json = cJSON_PrintUnformatted(root);
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, json);
    free(json);
    cJSON_Delete(root);
    return ESP_OK;
}

static esp_err_t portal_api_handler_connect (httpd_req_t *req)
{
    char buf[256] = {0};
    int len = httpd_req_recv(req, buf, sizeof(buf) - 1);
    if (len <= 0)
        return ESP_FAIL;

    cJSON *root = cJSON_Parse(buf);
    cJSON *ssid = cJSON_GetObjectItem(root, "ssid");
    cJSON *pass = cJSON_GetObjectItem(root, "pass");

    if (!ssid || !pass)
    {
        cJSON_Delete(root);
        return ESP_FAIL;
    }

    wifi_manager_save_credentials(ssid->valuestring, pass->valuestring);
    cJSON_Delete(root);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"status\":\"ok\"}");

    // stop AP and connect to STA after response is sent
    // small delay so response reaches the client
    vTaskDelay(pdMS_TO_TICKS(500));
    esp_wifi_stop();
    wifi_manager_start_sta();

    return ESP_OK;
}

// --- main page handlers ---

static esp_err_t mydev_api_handler_home (httpd_req_t *req)
{
    httpd_resp_set_type(req, "text/html");
    httpd_resp_send(req, (const char *)home_html_start, home_html_end - home_html_start);
    return ESP_OK;
}

static esp_err_t mydev_api_handler_status (httpd_req_t *req)
{
    // ── 1. uptime (seconds) ──────────────────────────────────
    int64_t uptime_sec = esp_timer_get_time() / 1000000;

    // ── 2. free heap (bytes) ─────────────────────────────────
    uint32_t heap = esp_get_free_heap_size();

    // ── 3. chip temperature ──────────────────────────────────
    float temp = 0.0f;
#if SOC_TEMP_SENSOR_SUPPORTED
    if (s_temp_sensor)
    {
        temperature_sensor_get_celsius(s_temp_sensor, &temp);
    }
#endif

    // ── 4. wifi info ─────────────────────────────────────────
    char ssid[33] = "—";
    char ip[16] = "—";
    char mac[18] = "—";
    int rssi = 0;

    // SSID + RSSI from AP info (only valid in STA mode while connected)
    wifi_ap_record_t ap_info = {0};
    if (esp_wifi_sta_get_ap_info(&ap_info) == ESP_OK)
    {
        strlcpy(ssid, (char *)ap_info.ssid, sizeof(ssid));
        rssi = ap_info.rssi;
    }

    // IP address from default STA netif
    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (netif)
    {
        esp_netif_ip_info_t ip_info = {0};
        if (esp_netif_get_ip_info(netif, &ip_info) == ESP_OK)
        {
            snprintf(ip, sizeof(ip), IPSTR, IP2STR(&ip_info.ip));
        }
    }

    // MAC address
    uint8_t mac_bytes[6] = {0};
    if (esp_wifi_get_mac(WIFI_IF_STA, mac_bytes) == ESP_OK)
    {
        snprintf(mac,
                 sizeof(mac),
                 "%02X:%02X:%02X:%02X:%02X:%02X",
                 mac_bytes[0],
                 mac_bytes[1],
                 mac_bytes[2],
                 mac_bytes[3],
                 mac_bytes[4],
                 mac_bytes[5]);
    }

    // ── 5. firmware info ─────────────────────────────────────
    const esp_app_desc_t *app_desc = esp_app_get_description();

    // running partition label (factory / ota_0 / ota_1)
    const esp_partition_t *partition = esp_ota_get_running_partition();

    // SHA256 of running app image
    char sha256_hex[65] = "—";
    uint8_t sha256_raw[32] = {0};
    if (esp_partition_get_sha256(partition, sha256_raw) == ESP_OK)
    {
        for (int i = 0; i < 32; i++)
        {
            snprintf(sha256_hex + i * 2, 3, "%02x", sha256_raw[i]);
        }
    }

    // ── 6. build response ────────────────────────────────────
    char response[512];
    snprintf(response,
             sizeof(response),
             "{"
             "\"uptime\":%lld,"
             "\"heap\":%lu,"
             "\"temp\":%.1f,"
             "\"ssid\":\"%s\","
             "\"ip\":\"%s\","
             "\"mac\":\"%s\","
             "\"rssi\":%d,"
             "\"version\":\"%s\","
             "\"idf_ver\":\"%s\","
             "\"partition\":\"%s\","
             "\"sha256\":\"%s\""
             "}",
             uptime_sec,
             (unsigned long)heap,
             temp,
             ssid,
             ip,
             mac,
             rssi,
             app_desc->version,
             esp_get_idf_version(),
             partition->label,
             sha256_hex);

    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, response);
    return ESP_OK;
}

static esp_err_t mydev_api_handler_reboot (httpd_req_t *req)
{
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"status\":\"rebooting\"}");
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
    return ESP_OK;
}

static esp_err_t mydev_api_handler_reset_wifi (httpd_req_t *req)
{
    wifi_manager_clear_credentials();
    httpd_resp_set_type(req, "application/json");
    httpd_resp_sendstr(req, "{\"status\":\"credentials cleared\"}");
    vTaskDelay(pdMS_TO_TICKS(1000));
    esp_restart();
    return ESP_OK;
}

// --- server lifecycle ---

void http_server_start_portal (void)
{
    dns_server_start();

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    config.max_uri_handlers = 8;
    httpd_start(&server, &config);
    httpd_register_err_handler(server, HTTPD_404_NOT_FOUND, portal_api_handler_404);

    // main portal page
    httpd_register_uri_handler(server,
                               &(httpd_uri_t){
                                   .uri = "/",
                                   .method = HTTP_GET,
                                   .handler = portal_api_handler_home,
                               });

    // WiFi scan API
    httpd_register_uri_handler(server,
                               &(httpd_uri_t){
                                   .uri = "/api/scan",
                                   .method = HTTP_GET,
                                   .handler = portal_api_handler_scan,
                               });

    // connect API
    httpd_register_uri_handler(server,
                               &(httpd_uri_t){
                                   .uri = "/api/connect",
                                   .method = HTTP_POST,
                                   .handler = portal_api_handler_connect,
                               });

    // captive portal detection redirects
    // iOS probes /hotspot-detect.html, Android probes /generate_204
    httpd_register_uri_handler(server,
                               &(httpd_uri_t){
                                   .uri = "/hotspot-detect.html",
                                   .method = HTTP_GET,
                                   .handler = portal_api_handler_redirect,
                               });
    httpd_register_uri_handler(server,
                               &(httpd_uri_t){
                                   .uri = "/generate_204",
                                   .method = HTTP_GET,
                                   .handler = portal_api_handler_redirect,
                               });

    ESP_LOGI(TAG, "Portal server started");
}

void http_server_start_mydev (void)
{
#if SOC_TEMP_SENSOR_SUPPORTED
    temperature_sensor_config_t cfg = TEMPERATURE_SENSOR_CONFIG_DEFAULT(10, 80);
    ESP_ERROR_CHECK(temperature_sensor_install(&cfg, &s_temp_sensor));
    ESP_ERROR_CHECK(temperature_sensor_enable(s_temp_sensor));
#endif

    // start mDNS so device is reachable as http://mydevice.local
    mdns_init();
    mdns_hostname_set("mydevice");
    mdns_instance_name_set("My ESP32 Device");
    mdns_service_add(NULL, "_http", "_tcp", 80, NULL, 0);
    // advertise the MQTT broker so the intercom NodeMCU can discover it by
    // service over the home LAN (resilient to this device's IP changing)
    mdns_service_add(NULL, "_mqtt", "_tcp", 1883, NULL, 0);

    httpd_config_t config = HTTPD_DEFAULT_CONFIG();
    httpd_start(&server, &config);

    httpd_register_uri_handler(
        server,
        &(httpd_uri_t){.uri = "/", .method = HTTP_GET, .handler = mydev_api_handler_home});

    httpd_register_uri_handler(server,
                               &(httpd_uri_t){
                                   .uri = "/api/status",
                                   .method = HTTP_GET,
                                   .handler = mydev_api_handler_status,
                               });

    // reboot
    httpd_register_uri_handler(server,
                               &(httpd_uri_t){
                                   .uri = "/api/reboot",
                                   .method = HTTP_POST, // not HTTP_GET
                                   .handler = mydev_api_handler_reboot,
                               });

    // reset wifi
    httpd_register_uri_handler(server,
                               &(httpd_uri_t){
                                   .uri = "/api/reset-wifi",
                                   .method = HTTP_POST, // not HTTP_GET
                                   .handler = mydev_api_handler_reset_wifi,
                               });

    ESP_LOGI(TAG, "Main server started — http://mydevice.local");
}

void http_server_stop (void)
{
    dns_server_stop();
    if (server)
    {
        httpd_stop(server);
        server = NULL;
    }
}