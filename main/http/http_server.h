
#pragma once
#include "esp_http_server.h"

void http_server_start_portal (void); // captive portal mode
void http_server_start_mydev (void);  // normal mode after connected
void http_server_stop (void);