#pragma once

#include <stddef.h>

/* Callback for local (hub-internal) subscriptions — no TCP needed. */
typedef void (*mqtt_local_cb_t)(const char *topic, const char *payload, int plen);

/* Start the TCP MQTT broker on port 1883.  Call once after WiFi is connected. */
void mqtt_broker_start(void);

/* Publish from hub code directly into the broker's routing table.
   Routes to both TCP clients and local callbacks registered below.   */
void mqtt_broker_publish_local(const char *topic, const char *payload, int plen);

/* Register a local (in-process) subscriber.
   Must be called after mqtt_broker_start() and before any clients connect. */
void mqtt_broker_subscribe_local(const char *topic, mqtt_local_cb_t cb);
