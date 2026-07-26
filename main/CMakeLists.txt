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
        "net/https_client.c"
        "google/google_auth.c"
        "google/gsheets.c"
        "features/budget.c"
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
        mbedtls             # RS256 JWT signing for the Google service account
        mdns
        nvs_flash
        cjson
        lwip                # BSD socket API for MQTT broker
)

# embed HTML files into the binary
target_add_binary_data(${COMPONENT_TARGET} "www/index.html" TEXT)
target_add_binary_data(${COMPONENT_TARGET} "www/home.html"  TEXT)

# Google service-account private key (gitignored — see certs/README.md)
if(NOT EXISTS "${COMPONENT_DIR}/certs/google_sa_key.pem")
    message(FATAL_ERROR
        "main/certs/google_sa_key.pem is missing. "
        "Extract it from the service-account JSON — see main/certs/README.md.")
endif()
target_add_binary_data(${COMPONENT_TARGET} "certs/google_sa_key.pem" TEXT)