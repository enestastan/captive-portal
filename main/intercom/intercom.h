#pragma once

/* Initialize intercom module — subscribe to ring/status topics locally.
   Call after mqtt_broker_start(). */
void intercom_init (void);

/* Register Telegram commands: /door_open and /ring_sim.
   Call after telegram_bot_init() and before telegram_bot_start(). */
void intercom_cmds_init (void);
