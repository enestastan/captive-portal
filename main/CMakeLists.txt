idf_component_register(
    SRCS
        "main.c"
        "device_monitor.c"
        "wifi/wifi_manager.c"
        "http/http_server.c"
        "dns/dns_server.c"
        "telegram/telegram_bot.c"
        "features/builtins.c"
        "features/timed_jobs.c"
        "mqtt/mqtt_broker.c"
        "intercom/intercom.c"
    INCLUDE_DIRS "."
    REQUIRES
        driver
        esp_driver_tsens    # temperature sensor component
        esp_app_format      # esp_app_get_description()
        app_update          # esp_ota_get_running_partition(), esp_partition_get_sha256()
        esp_timer
        esp_wifi
        esp_netif
        esp_event
        esp_http_server
        esp_http_client     # HTTPS calls to Telegram API
        esp-tls             # TLS + certificate bundle
        mdns
        nvs_flash
        cjson
        lwip                # BSD socket API for MQTT broker
)

# embed HTML files into the binary
target_add_binary_data(${COMPONENT_TARGET} "www/index.html" TEXT)
target_add_binary_data(${COMPONENT_TARGET} "www/home.html"  TEXT)