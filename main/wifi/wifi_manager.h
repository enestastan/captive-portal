
#pragma once
#include "esp_err.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/event_groups.h"

#define WIFI_CONNECTED_BIT BIT0
#define WIFI_FAIL_BIT      BIT1

extern EventGroupHandle_t wifi_event_group;

void wifi_manager_init (void);
bool wifi_manager_has_credentials (void);
esp_err_t wifi_manager_save_credentials (const char *ssid, const char *pass);
void wifi_manager_start_ap (void);
void wifi_manager_start_sta (void);
void wifi_manager_clear_credentials (void);