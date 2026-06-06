#pragma once

/* Call once after mqtt_broker_start(), wifi_manager_start_*(), and telegram_bot_init(). */
void device_monitor_init(void);
