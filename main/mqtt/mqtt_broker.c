/*
 * Minimal MQTT 3.1.1 broker for ESP-IDF.
 * Supports: CONNECT, PUBLISH (QoS 0), SUBSCRIBE, PINGREQ, DISCONNECT.
 * Max 8 simultaneous TCP clients, exact-match topics, no persistence.
 */

#include "mqtt_broker.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "lwip/sockets.h"
#include <errno.h>
#include <string.h>

#define TAG            "mqtt_broker"
#define BROKER_PORT    1883
#define MAX_CLIENTS    8
#define MAX_SUBS       48 /* total subscriptions across all TCP clients */
#define MAX_LOCAL_SUBS 8
#define MAX_TOPIC_LEN  64
#define MAX_PKT_BUF    640 /* max inbound packet body (topic 64 + payload 512 + overhead) */
#define SOCK_TIMEOUT_S 45  /* recv timeout per client — > PubSubClient keepalive (15 s) */

/* ── data structures ──────────────────────────────────────────────────────── */

typedef struct
{
    int fd;
    bool active;
    char id[32];
} client_t;

typedef struct
{
    int client_idx; /* -1 = free */
    char topic[MAX_TOPIC_LEN];
} sub_t;

typedef struct
{
    char topic[MAX_TOPIC_LEN];
    mqtt_local_cb_t cb;
} local_sub_t;

static client_t s_clients[MAX_CLIENTS];
static sub_t s_subs[MAX_SUBS];
static local_sub_t s_local[MAX_LOCAL_SUBS];
static int s_local_cnt = 0;
static SemaphoreHandle_t s_lock;
static mqtt_client_event_cb_t s_client_event_cb = NULL;

/* ── helpers ──────────────────────────────────────────────────────────────── */

/* Reliable read — loops until all bytes arrive or connection is gone. */
static int recv_all (int fd, void *buf, int len)
{
    int total = 0;
    uint8_t *p = (uint8_t *)buf;
    while (total < len)
    {
        int n = recv(fd, p + total, len - total, 0);
        if (n <= 0)
            return n == 0 ? 0 : -1;
        total += n;
    }
    return total;
}

/* Decode MQTT variable-length remaining-length field from socket. */
static int recv_remaining (int fd)
{
    int val = 0, shift = 0;
    uint8_t b;
    do
    {
        if (recv_all(fd, &b, 1) != 1)
            return -1;
        val |= (b & 0x7F) << shift;
        shift += 7;
        if (shift > 21)
            return -1;
    } while (b & 0x80);
    return val;
}

/* Encode MQTT variable-length remaining-length into buf; return bytes written. */
static int encode_remaining (uint8_t *buf, int val)
{
    int n = 0;
    do
    {
        uint8_t b = val & 0x7F;
        val >>= 7;
        if (val)
            b |= 0x80;
        buf[n++] = b;
    } while (val);
    return n;
}

/* ── publish routing ──────────────────────────────────────────────────────── */

static void route_publish (int src_fd, const char *topic, const uint8_t *payload, int plen)
{
    int tlen = strlen(topic);
    int remaining = 2 + tlen + plen;

    /* build QoS-0 PUBLISH packet */
    uint8_t pkt[MAX_PKT_BUF + 8];
    pkt[0] = 0x30;
    int hlen = 1 + encode_remaining(pkt + 1, remaining);
    pkt[hlen] = tlen >> 8;
    pkt[hlen + 1] = tlen & 0xFF;
    memcpy(pkt + hlen + 2, topic, tlen);
    int off = hlen + 2 + tlen;
    if (off + plen > (int)sizeof(pkt))
    {
        ESP_LOGW(TAG, "route_publish: payload too large (%d)", plen);
        return;
    }
    if (plen > 0)
        memcpy(pkt + off, payload, plen);
    int pkt_len = off + plen;

    /* collect targets under lock — don't call send/callbacks while locked */
    int fds[MAX_CLIENTS];
    int nfd = 0;
    mqtt_local_cb_t cbs[MAX_LOCAL_SUBS];
    int ncb = 0;

    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < MAX_SUBS; i++)
    {
        if (s_subs[i].client_idx < 0)
            continue;
        if (strcmp(s_subs[i].topic, topic) != 0)
            continue;
        int ci = s_subs[i].client_idx;
        if (s_clients[ci].active && s_clients[ci].fd != src_fd)
            fds[nfd++] = s_clients[ci].fd;
    }
    for (int i = 0; i < s_local_cnt; i++)
    {
        if (strcmp(s_local[i].topic, topic) == 0)
            cbs[ncb++] = s_local[i].cb;
    }
    xSemaphoreGive(s_lock);

    for (int i = 0; i < nfd; i++)
        send(fds[i], pkt, pkt_len, 0);

    /* Local callbacks receive a NUL-terminated payload (contract relied upon by
       subscribers so they can treat it as a C string without copying). */
    char pay_str[plen + 1];
    memcpy(pay_str, payload, plen);
    pay_str[plen] = '\0';
    for (int i = 0; i < ncb; i++)
        cbs[i](topic, pay_str, plen);

    ESP_LOGD(TAG, "PUBLISH '%s' (%d bytes) → %d TCP + %d local", topic, plen, nfd, ncb);
}

/* ── client slot management ───────────────────────────────────────────────── */

static int alloc_client (int fd)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    for (int i = 0; i < MAX_CLIENTS; i++)
    {
        if (!s_clients[i].active)
        {
            s_clients[i].fd = fd;
            s_clients[i].active = true;
            s_clients[i].id[0] = '\0';
            xSemaphoreGive(s_lock);
            return i;
        }
    }
    xSemaphoreGive(s_lock);
    return -1;
}

static void free_client (int idx)
{
    char id[32];
    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(id, s_clients[idx].id, sizeof(id));
    close(s_clients[idx].fd);
    s_clients[idx].active = false;
    for (int i = 0; i < MAX_SUBS; i++)
        if (s_subs[i].client_idx == idx)
            s_subs[i].client_idx = -1;
    xSemaphoreGive(s_lock);
    ESP_LOGI(TAG, "Client [%d] disconnected", idx);
    if (s_client_event_cb && id[0])
        s_client_event_cb(id, false);
}

/* ── CONNECT handler ──────────────────────────────────────────────────────── */

static bool handle_connect (int fd, int idx, const uint8_t *buf, int len)
{
    /* Variable header layout (MQTT 3.1.1):
       [0-1] protocol name length  (0x00 0x04)
       [2-5] protocol name         ("MQTT")
       [6]   protocol level        (0x04)
       [7]   connect flags
       [8-9] keep alive
       Payload starts at offset 10: client_id length (2) + client_id  */
    if (len < 4)
        return false;
    int name_len = (buf[0] << 8) | buf[1];  /* detect 3.1 vs 3.1.1 */
    int var_hdr = 2 + name_len + 1 + 1 + 2; /* name_len_field + name + level + flags + ka */
    if (len < var_hdr + 2)
        return false;

    int cid_len = (buf[var_hdr] << 8) | buf[var_hdr + 1];
    char cid[32] = {0};
    if (cid_len > 0)
    {
        int copy = cid_len < (int)sizeof(cid) - 1 ? cid_len : (int)sizeof(cid) - 1;
        if (var_hdr + 2 + copy <= len)
            memcpy(cid, buf + var_hdr + 2, copy);
    }

    xSemaphoreTake(s_lock, portMAX_DELAY);
    strlcpy(s_clients[idx].id, cid, sizeof(s_clients[idx].id));
    xSemaphoreGive(s_lock);

    uint8_t ack[] = {0x20, 0x02, 0x00, 0x00}; /* CONNACK, accepted, no session */
    send(fd, ack, 4, 0);
    ESP_LOGI(TAG, "Client [%d] CONNECT id='%s'", idx, cid);
    if (s_client_event_cb && cid[0])
        s_client_event_cb(cid, true);
    return true;
}

/* ── SUBSCRIBE handler ────────────────────────────────────────────────────── */

static void handle_subscribe (int fd, int idx, const uint8_t *buf, int len)
{
    if (len < 5)
        return;
    uint16_t msg_id = (buf[0] << 8) | buf[1];
    int pos = 2;
    int n = 0;

    while (pos + 2 < len && n < 8)
    {
        int tlen = (buf[pos] << 8) | buf[pos + 1];
        pos += 2;
        if (tlen <= 0 || pos + tlen + 1 > len)
            break;

        char topic[MAX_TOPIC_LEN] = {0};
        int copy = tlen < (int)sizeof(topic) - 1 ? tlen : (int)sizeof(topic) - 1;
        memcpy(topic, buf + pos, copy);
        pos += tlen + 1; /* skip topic bytes + QoS byte */

        xSemaphoreTake(s_lock, portMAX_DELAY);
        for (int i = 0; i < MAX_SUBS; i++)
        {
            if (s_subs[i].client_idx == -1)
            {
                s_subs[i].client_idx = idx;
                strlcpy(s_subs[i].topic, topic, sizeof(s_subs[i].topic));
                break;
            }
        }
        xSemaphoreGive(s_lock);

        n++;
        ESP_LOGI(TAG, "Client [%d] SUBSCRIBE '%s'", idx, topic);
    }

    /* SUBACK: remaining = 2 (msg_id) + n (return codes) */
    uint8_t suback[12];
    int slen = 0;
    suback[slen++] = 0x90;
    suback[slen++] = (uint8_t)(2 + n);
    suback[slen++] = msg_id >> 8;
    suback[slen++] = msg_id & 0xFF;
    for (int i = 0; i < n; i++)
        suback[slen++] = 0x00; /* granted QoS 0 */
    send(fd, suback, slen, 0);
}

/* ── per-client task ──────────────────────────────────────────────────────── */

static void client_task (void *arg)
{
    int idx = (int)(intptr_t)arg;
    int fd = s_clients[idx].fd;

    struct timeval tv = {.tv_sec = SOCK_TIMEOUT_S, .tv_usec = 0};
    setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));

    uint8_t buf[MAX_PKT_BUF];
    bool connected = false;

    while (1)
    {
        uint8_t fhdr;
        if (recv_all(fd, &fhdr, 1) != 1)
            break;

        int rlen = recv_remaining(fd);
        if (rlen < 0)
            break;

        if (rlen > (int)sizeof(buf))
        {
            /* drain oversized packet */
            int rem = rlen;
            while (rem > 0)
            {
                int chunk = rem < (int)sizeof(buf) ? rem : (int)sizeof(buf);
                int n = recv(fd, buf, chunk, 0);
                if (n <= 0)
                    goto done;
                rem -= n;
            }
            continue;
        }

        if (rlen > 0 && recv_all(fd, buf, rlen) != rlen)
            break;

        uint8_t ptype = fhdr & 0xF0;

        if (ptype == 0x10)
        { /* CONNECT */
            if (!handle_connect(fd, idx, buf, rlen))
                break;
            connected = true;
        }
        else if (!connected)
        {
            break; /* first packet must be CONNECT */
        }
        else if (ptype == 0x30)
        { /* PUBLISH QoS 0 */
            if (rlen < 2)
                continue;
            int tlen = (buf[0] << 8) | buf[1];
            if (tlen <= 0 || 2 + tlen > rlen)
                continue;
            char topic[MAX_TOPIC_LEN] = {0};
            int copy = tlen < (int)sizeof(topic) - 1 ? tlen : (int)sizeof(topic) - 1;
            memcpy(topic, buf + 2, copy);
            route_publish(fd, topic, buf + 2 + tlen, rlen - 2 - tlen);
        }
        else if (ptype == 0x80)
        { /* SUBSCRIBE */
            handle_subscribe(fd, idx, buf, rlen);
        }
        else if (ptype == 0xC0)
        { /* PINGREQ */
            uint8_t pong[] = {0xD0, 0x00};
            send(fd, pong, 2, 0);
        }
        else if (ptype == 0xE0)
        { /* DISCONNECT */
            break;
        }
        else
        {
            ESP_LOGW(TAG, "Unknown packet type 0x%02x from client [%d]", fhdr, idx);
        }
    }

done:
    free_client(idx);
    vTaskDelete(NULL);
}

/* ── accept task ──────────────────────────────────────────────────────────── */

static void accept_task (void *arg)
{
    int srv = socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    if (srv < 0)
    {
        ESP_LOGE(TAG, "socket() failed: %d", errno);
        vTaskDelete(NULL);
        return;
    }

    int yes = 1;
    setsockopt(srv, SOL_SOCKET, SO_REUSEADDR, &yes, sizeof(yes));

    struct sockaddr_in addr = {
        .sin_family = AF_INET,
        .sin_port = htons(BROKER_PORT),
        .sin_addr.s_addr = htonl(INADDR_ANY),
    };
    if (bind(srv, (struct sockaddr *)&addr, sizeof(addr)) != 0)
    {
        ESP_LOGE(TAG, "bind() failed: %d", errno);
        close(srv);
        vTaskDelete(NULL);
        return;
    }

    listen(srv, MAX_CLIENTS);
    ESP_LOGI(TAG, "MQTT broker listening on port %d", BROKER_PORT);

    while (1)
    {
        struct sockaddr_in cli_addr;
        socklen_t cli_len = sizeof(cli_addr);
        int cli_fd = accept(srv, (struct sockaddr *)&cli_addr, &cli_len);
        if (cli_fd < 0)
        {
            vTaskDelay(pdMS_TO_TICKS(100));
            continue;
        }

        int idx = alloc_client(cli_fd);
        if (idx < 0)
        {
            ESP_LOGW(TAG, "Client table full, rejecting");
            close(cli_fd);
            continue;
        }

        char name[16];
        snprintf(name, sizeof(name), "mqtt_c%d", (uint8_t)idx);
        xTaskCreate(client_task, name, (4096 + 1024), (void *)(intptr_t)idx, 5, NULL);
    }
}

/* ── public API ───────────────────────────────────────────────────────────── */

void mqtt_broker_start (void)
{
    s_lock = xSemaphoreCreateMutex();
    for (int i = 0; i < MAX_CLIENTS; i++)
        s_clients[i].active = false;
    for (int i = 0; i < MAX_SUBS; i++)
        s_subs[i].client_idx = -1;

    xTaskCreate(accept_task, "mqtt_broker", 4096, NULL, 5, NULL);
    ESP_LOGI(TAG, "MQTT broker started");
}

void mqtt_broker_publish_local (const char *topic, const char *payload, int plen)
{
    route_publish(-1, topic, (const uint8_t *)payload, plen);
}

void mqtt_broker_set_client_event_cb (mqtt_client_event_cb_t cb)
{
    s_client_event_cb = cb;
}

void mqtt_broker_subscribe_local (const char *topic, mqtt_local_cb_t cb)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    if (s_local_cnt < MAX_LOCAL_SUBS)
    {
        strlcpy(s_local[s_local_cnt].topic, topic, sizeof(s_local[0].topic));
        s_local[s_local_cnt].cb = cb;
        s_local_cnt++;
        ESP_LOGI(TAG, "Local subscription: '%s'", topic);
    }
    else
    {
        ESP_LOGW(TAG, "Local sub table full");
    }
    xSemaphoreGive(s_lock);
}
