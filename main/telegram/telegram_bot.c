#include "telegram_bot.h"
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "nvs.h"
#include <stdlib.h>
#include <string.h>

#define TAG             "telegram"
#define MAX_COMMANDS    32
#define MAX_CALLBACKS   8
#define RESP_BUF_CAP    4096
#define STARTUP_MSG_CAP 512
#define API_URL_FMT     "https://api.telegram.org/bot%s/%s"
#define NVS_NS          "telegram"
#define NVS_KEY_OFF     "offset"

/* Recovery ladder for the poll loop, measured as *time since the last
   successful getUpdates* rather than a raw failure count. An expired long poll
   and a socket torn down mid-response are routine events, not errors; counting
   them meant a rough patch of connectivity could march a perfectly healthy
   device all the way to a reboot. Only a genuine stall — nothing succeeded for
   minutes on end — escalates.

     ≥ POLL_STALL_RECYCLE_MS  rebuild the client handle once, to shed wedged
                              transport state
     ≥ POLL_STALL_REBOOT_MS   restart, but only while the station is still
                              associated: heap exhaustion is not recoverable in
                              place, whereas a dead uplink is not fixed by
                              rebooting and would turn every outage into a
                              reboot loop. */
#define POLL_RETRY_MS         5000
#define POLL_STALL_RECYCLE_MS (2 * 60 * 1000)
#define POLL_STALL_REBOOT_MS  (15 * 60 * 1000)

/* Heap telemetry. One line every N polls (~8 min at a 30 s poll) is enough to
   tell a leak from fragmentation over a multi-day run: total_free trending down
   is a leak, total_free flat with largest_free_block shrinking and free_blocks
   climbing is fragmentation. */
#define HEAP_REPORT_EVERY 16

/* Below this, a TLS handshake can no longer be attempted and the device is
   effectively unreachable — a silent lockout. Restart deliberately instead:
   not a fix, but it converts an indefinite outage into a bounded one. */
#define HEAP_FLOOR_BYTES 24576

/* A send needs one contiguous block for the TLS record buffers. Below this we
   expect the handshake to fail, so pace the retry rather than hammering. */
#define SEND_MIN_BLOCK 20480
#define SEND_RETRY_MS  5000

/* Outbound message queue. Notification-style sends (send_message/send_default)
   are invoked from arbitrary task contexts — the MQTT broker client task, the
   esp_timer task, etc. — whose stacks are far too small for a TLS handshake
   (~8-10 KB). Enqueue the text and let one dedicated sender task with an
   adequate stack own all the HTTPS. */
#define OUTBOX_DEPTH    16
#define SENDER_STACK    10240
#define OUTBOX_TEXT_CAP 1024

typedef struct
{
    const char *prefix;
    bot_callback_handler_t handler;
} callback_entry_t;

typedef struct
{
    int64_t chat_id;
    int64_t message_id;
    char command[32];
} pending_reply_t;

static bot_command_t s_commands[MAX_COMMANDS];
static int s_cmd_count = 0;
static callback_entry_t s_callbacks[MAX_CALLBACKS];
static int s_cb_count = 0;
static pending_reply_t s_pending = {0};
static int64_t s_chat_id = 0;
static TaskHandle_t s_poll_task = NULL;
static char s_startup_msg[STARTUP_MSG_CAP] = {0};

typedef struct
{
    int64_t chat_id;
    char *text; /* heap-allocated; sender task frees */
} outbox_msg_t;

static QueueHandle_t s_outbox = NULL;
/* Outstanding messages: incremented before enqueue, decremented after the send
   completes. Lets telegram_bot_flush() wait for true drain (queued + in-flight). */
static volatile int s_outbox_pending = 0;

static void sender_task (void *arg);

/* ── HTTP helper ──────────────────────────────────────────────────────── */

typedef struct
{
    char *buf;
    int len;
    int cap;
} resp_buf_t;

static esp_err_t http_event_cb (esp_http_client_event_t *evt)
{
    resp_buf_t *r = evt->user_data;
    if (evt->event_id == HTTP_EVENT_ON_DATA && r)
    {
        int copy = evt->data_len;
        if (r->len + copy >= r->cap)
            copy = r->cap - r->len - 1;
        if (copy > 0)
        {
            memcpy(r->buf + r->len, evt->data, copy);
            r->len += copy;
            r->buf[r->len] = '\0';
        }
    }
    return ESP_OK;
}

/* Log free heap alongside the largest free block and the block count. The three
   together separate the two failure modes that otherwise look identical: total
   falling is a leak, total flat with largest shrinking is fragmentation. */
static void log_heap (const char *why)
{
    multi_heap_info_t info;
    heap_caps_get_info(&info, MALLOC_CAP_8BIT);
    ESP_LOGI(TAG,
             "heap[%s] free=%u largest=%u blocks=%u minfree=%u",
             why,
             (unsigned)info.total_free_bytes,
             (unsigned)info.largest_free_block,
             (unsigned)info.free_blocks,
             (unsigned)info.minimum_free_bytes);
}

/* Ordinary transport events, not faults: the long poll expired with nothing to
   report (EAGAIN), or lwIP tore the connection down while the response headers
   were still arriving (FETCH_HEADER / CONNECTION_CLOSED — ECONNABORTED after
   unanswered keepalive probes). Both mean "reconnect and try again"; logging
   them at ERROR buried the failures that actually matter. */
static bool is_benign_transport_err (esp_err_t err)
{
    return err == ESP_ERR_HTTP_EAGAIN || err == ESP_ERR_HTTP_FETCH_HEADER ||
           err == ESP_ERR_HTTP_CONNECTION_CLOSED;
}

/* Execute a request already prepared on |client| and parse the collected body.
   The handle is left open on success so keep-alive can carry the next request;
   on any failure the socket is closed so the next attempt redials.
   Returns parsed JSON (caller must cJSON_Delete) or NULL. */
static cJSON *api_run (esp_http_client_handle_t client, resp_buf_t *resp, const char *method)
{
    resp->len = 0;
    resp->buf[0] = '\0';

    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);

    if (err != ESP_OK)
    {
        if (is_benign_transport_err(err))
        {
            ESP_LOGD(TAG, "%s dropped (%s), reconnecting", method, esp_err_to_name(err));
        }
        else
        {
            ESP_LOGE(TAG,
                     "HTTP %s err %s (status=%d, free=%u largest=%u, body=%.120s)",
                     method,
                     esp_err_to_name(err),
                     status,
                     (unsigned)esp_get_free_heap_size(),
                     (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
                     resp->buf);
        }
        esp_http_client_close(client);
        return NULL;
    }
    if (status != 200)
    {
        /* Telegram puts error_code/description in the body of its 4xx replies,
           so the truncated body is the diagnosis: 401 bad token, 409 a second
           poller or a webhook still registered, 429 rate limit + retry_after. */
        ESP_LOGE(TAG, "API %s status %d: %.120s", method, status, resp->buf);
        esp_http_client_close(client);
        return NULL;
    }

    return cJSON_Parse(resp->buf);
}

/* Call a Telegram Bot API method on a throwaway client.  Returns parsed JSON
   (caller must cJSON_Delete) or NULL on error.  |body| non-NULL → POST with
   JSON.  Used by the send/edit/delete paths, which run a few times a day; the
   30 s poll loop has its own persistent client (see poll_client_ensure). */
static cJSON *api_call (const char *method, const char *body, int timeout_ms)
{
    char url[320];
    snprintf(url, sizeof(url), API_URL_FMT, CONFIG_TELEGRAM_BOT_TOKEN, method);

    char *buf = calloc(1, RESP_BUF_CAP);
    if (!buf)
        return NULL;
    resp_buf_t resp = {.buf = buf, .len = 0, .cap = RESP_BUF_CAP};

    esp_http_client_config_t cfg = {
        .url = url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = timeout_ms,
        .event_handler = http_event_cb,
        .user_data = &resp,
        .buffer_size = 2048,
        .buffer_size_tx = 1024,
    };
    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client)
    {
        free(buf);
        return NULL;
    }

    if (body)
    {
        esp_http_client_set_method(client, HTTP_METHOD_POST);
        esp_http_client_set_header(client, "Content-Type", "application/json");
        esp_http_client_set_post_field(client, body, strlen(body));
    }

    cJSON *json = api_run(client, &resp, method);
    esp_http_client_cleanup(client);
    free(buf);
    return json;
}

/* ── persistent poll client ───────────────────────────────────────────────
   getUpdates runs ~2,900 times a day. Building a client per iteration meant
   the same number of mbedtls_ssl_setup() calls, each demanding a contiguous
   16 KB record buffer — the largest allocation this firmware makes, and the
   one that grinds the heap into unusable slivers. One long-lived keep-alive
   handle takes those buffers once, at boot, while the heap is still clean.
   Owned exclusively by poll_task, so the shared resp_buf_t needs no lock. */

static esp_http_client_handle_t s_poll_client = NULL;
static resp_buf_t s_poll_resp = {0};

static void poll_client_destroy (void)
{
    if (s_poll_client)
    {
        esp_http_client_cleanup(s_poll_client);
        s_poll_client = NULL;
    }
}

static bool poll_client_ensure (int timeout_ms)
{
    if (s_poll_client)
        return true;

    if (!s_poll_resp.buf)
    {
        s_poll_resp.buf = calloc(1, RESP_BUF_CAP);
        if (!s_poll_resp.buf)
            return false;
        s_poll_resp.cap = RESP_BUF_CAP;
    }

    /* Placeholder URL — poll_task rewrites it with the live offset each pass.
       esp_http_client_init() only needs a parseable one to fix the host. */
    char url[320];
    snprintf(url, sizeof(url), API_URL_FMT, CONFIG_TELEGRAM_BOT_TOKEN, "getUpdates");

    esp_http_client_config_t cfg = {
        .url = url,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = timeout_ms,
        .event_handler = http_event_cb,
        .user_data = &s_poll_resp,
        .buffer_size = 2048,
        .buffer_size_tx = 1024,
        .keep_alive_enable = true,
        /* IDF's 5 s/5 s/3 defaults give up ~15 s into a connection that is
           merely slow, which is how a long poll spends most of its life. At
           10 s/10 s/3 a genuinely dead peer is still detected within ~30 s,
           well inside the request timeout. */
        .keep_alive_idle = 10,
        .keep_alive_interval = 10,
        .keep_alive_count = 3,
    };
    s_poll_client = esp_http_client_init(&cfg);
    return s_poll_client != NULL;
}

/* ── command dispatch ─────────────────────────────────────────────────── */

static void dispatch_command (int64_t chat_id, const char *text)
{
    if (!text || text[0] != '/')
        return;

    /* extract "/command" (strip optional @botname suffix) */
    char cmd[64] = {0};
    const char *args = "";
    const char *space = strchr(text, ' ');
    if (space)
    {
        int len = space - text;
        if (len >= (int)sizeof(cmd))
            len = sizeof(cmd) - 1;
        memcpy(cmd, text, len);
        args = space + 1;
    }
    else
    {
        strlcpy(cmd, text, sizeof(cmd));
    }

    char *at = strchr(cmd, '@');
    if (at)
        *at = '\0';

    for (int i = 0; i < s_cmd_count; i++)
    {
        if (strcmp(cmd, s_commands[i].command) == 0)
        {
            s_commands[i].handler(chat_id, args);
            return;
        }
    }

    char reply[160];
    snprintf(reply,
             sizeof(reply),
             "Unknown command: %s\nUse /help to see available commands.",
             cmd);
    telegram_bot_send_message(chat_id, reply);
}

/* ── callback query dispatch ──────────────────────────────────────────── */

static void dispatch_callback (int64_t chat_id,
                               int64_t message_id,
                               const char *cb_id,
                               const char *data)
{
    for (int i = 0; i < s_cb_count; i++)
    {
        size_t plen = strlen(s_callbacks[i].prefix);
        if (strncmp(data, s_callbacks[i].prefix, plen) == 0)
        {
            s_callbacks[i].handler(chat_id, message_id, cb_id, data + plen);
            return;
        }
    }

    /* no handler — still must acknowledge to dismiss the spinner */
    telegram_bot_ack_answer(cb_id);
}

/* ── update-offset persistence ────────────────────────────────────────── */

static int64_t load_offset (void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK)
        return 0;
    int64_t off = 0;
    nvs_get_i64(h, NVS_KEY_OFF, &off);
    nvs_close(h);
    return off;
}

static void save_offset (int64_t offset)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK)
        return;
    nvs_set_i64(h, NVS_KEY_OFF, offset);
    nvs_commit(h);
    nvs_close(h);
}

/* ── self-heal reboot ─────────────────────────────────────────────────────
A reboot is the only way out of an exhausted or fragmented heap, but it should
be rare — see the POLL_STALL_* comment for what has to be true first. */
static void self_heal_restart (const char *why)
{
    log_heap("restart");
    ESP_LOGE(TAG, "self-heal restart: %s", why);
    esp_restart();
}

/* Don't reboot over a dead uplink — restarting fixes nothing while the router
   is down, and it would turn every outage longer than the threshold into a
   reboot loop. Only a station that is associated yet still cannot reach
   Telegram points at the local heap. */
static bool wifi_is_associated (void)
{
    wifi_ap_record_t ap;
    return esp_wifi_sta_get_ap_info(&ap) == ESP_OK;
}

/* ── long-polling task ────────────────────────────────────────────────── */

static void poll_task (void *arg)
{
    int64_t offset = load_offset();
    char url[320];
    const int poll_s = CONFIG_TELEGRAM_POLL_TIMEOUT;
    /* ≥10 s of margin over the server-side long poll. At +5 s a reply that
       Telegram merely sent late raced the socket timeout and was thrown away. */
    const int http_timeout = (poll_s + 10) * 1000;

    ESP_LOGI(TAG, "Long-polling started (timeout=%ds)", poll_s);

    /* emit the one-shot boot/reset status — queued to the sender task, which
       owns the TLS handshake that app_main's stack could not accommodate */
    if (s_startup_msg[0] != '\0')
    {
        telegram_bot_send_default(s_startup_msg);
        s_startup_msg[0] = '\0';
    }

    int64_t last_ok_us = esp_timer_get_time();
    bool recycled = false;
    unsigned polls = 0;

    log_heap("boot");

    while (1)
    {
        /* Checked every pass, success or failure: once the heap is this low the
           device can neither send nor handshake, so it is unreachable and only
           looks alive. Restart rather than sit there. */
        if (esp_get_free_heap_size() < HEAP_FLOOR_BYTES)
            self_heal_restart("free heap below floor");

        if (!poll_client_ensure(http_timeout))
        {
            ESP_LOGE(TAG, "Cannot build poll client — out of heap");
            vTaskDelay(pdMS_TO_TICKS(POLL_RETRY_MS));
            continue;
        }

        snprintf(url,
                 sizeof(url),
                 API_URL_FMT "?offset=%lld&timeout=%d&limit=5",
                 CONFIG_TELEGRAM_BOT_TOKEN,
                 "getUpdates",
                 offset,
                 poll_s);
        esp_http_client_set_url(s_poll_client, url);

        cJSON *resp = api_run(s_poll_client, &s_poll_resp, "getUpdates");
        if (!cJSON_IsTrue(cJSON_GetObjectItem(resp, "ok")))
        {
            /* resp == NULL is the common case (transport), and api_run has
               already logged it at the right level and closed the socket. A
               parsed ok=false is the rare one and the one worth naming. */
            if (resp)
            {
                cJSON *code = cJSON_GetObjectItem(resp, "error_code");
                cJSON *desc = cJSON_GetObjectItem(resp, "description");
                ESP_LOGW(TAG,
                         "getUpdates ok=false: %d %s",
                         cJSON_IsNumber(code) ? code->valueint : 0,
                         cJSON_IsString(desc) ? desc->valuestring : "(no description)");
                cJSON_Delete(resp);
            }

            /* |offset| is deliberately not advanced on any of these paths, or
               the updates Telegram was about to redeliver would be lost. */
            int64_t stall_ms = (esp_timer_get_time() - last_ok_us) / 1000;
            if (!recycled && stall_ms >= POLL_STALL_RECYCLE_MS)
            {
                ESP_LOGW(TAG, "no poll succeeded for %llds — rebuilding client", stall_ms / 1000);
                log_heap("stall");
                poll_client_destroy(); /* shed any wedged transport state */
                recycled = true;
            }
            if (stall_ms >= POLL_STALL_REBOOT_MS && wifi_is_associated())
                self_heal_restart("no successful poll for 15 min while associated");

            vTaskDelay(pdMS_TO_TICKS(POLL_RETRY_MS));
            continue;
        }
        last_ok_us = esp_timer_get_time();
        recycled = false;
        if (++polls % HEAP_REPORT_EVERY == 0)
            log_heap("poll");

        cJSON *result = cJSON_GetObjectItem(resp, "result");
        cJSON *update;

        /* Commit the offset for the whole batch up front, in one flash write.
           Two properties this ordering buys, both of which the previous
           per-update save inside the dispatch loop got only half right:
             - one nvs_commit() per poll instead of up to |limit|, which matters
               for flash endurance on a device meant to run for months;
             - the offset is durable *before* any handler runs, so a command
               that reboots (/reboot, /resetwifi) is not redelivered and does
               not turn into a reboot loop. */
        int64_t new_offset = offset;
        cJSON_ArrayForEach(update, result)
        {
            cJSON *uid = cJSON_GetObjectItem(update, "update_id");
            if (cJSON_IsNumber(uid) && (int64_t)uid->valuedouble >= new_offset)
                new_offset = (int64_t)uid->valuedouble + 1;
        }
        if (new_offset != offset)
        {
            offset = new_offset;
            save_offset(offset);
        }

        cJSON_ArrayForEach(update, result)
        {

            /* ── text message ─────────────────────────────────────────── */
            cJSON *msg = cJSON_GetObjectItem(update, "message");
            if (msg)
            {
                cJSON *chat = cJSON_GetObjectItem(msg, "chat");
                cJSON *text = cJSON_GetObjectItem(msg, "text");
                /* Every field is checked for type, not just presence: a
                   truncated or malformed response reaches this code too, and
                   ->valuestring / ->valuedouble on the wrong node is a crash. */
                cJSON *chat_id_j = cJSON_GetObjectItem(chat, "id");
                if (cJSON_IsString(text) && cJSON_IsNumber(chat_id_j))
                {
                    int64_t chat_id = (int64_t)chat_id_j->valuedouble;
                    if (s_chat_id != 0 && chat_id != s_chat_id)
                    {
                        ESP_LOGW(TAG, "Ignored chat %lld (authorised: %lld)", chat_id, s_chat_id);
                    }
                    else
                    {
                        ESP_LOGI(TAG, "Msg from %lld: %s", chat_id, text->valuestring);

                        /* check for a pending Force Reply response */
                        bool handled = false;
                        if (s_pending.chat_id == chat_id)
                        {
                            cJSON *reply_to = cJSON_GetObjectItem(msg, "reply_to_message");
                            if (reply_to)
                            {
                                cJSON *rto_mid = cJSON_GetObjectItem(reply_to, "message_id");
                                if (rto_mid &&
                                    (int64_t)rto_mid->valuedouble == s_pending.message_id)
                                {
                                    char cmd_line[192];
                                    snprintf(cmd_line,
                                             sizeof(cmd_line),
                                             "%s %s",
                                             s_pending.command,
                                             text->valuestring);
                                    s_pending.chat_id = 0; /* clear */
                                    dispatch_command(chat_id, cmd_line);
                                    handled = true;
                                }
                            }
                        }
                        if (!handled)
                            dispatch_command(chat_id, text->valuestring);
                    }
                }
            }

            /* ── inline button press ──────────────────────────────────── */
            cJSON *cbq = cJSON_GetObjectItem(update, "callback_query");
            if (cbq)
            {
                cJSON *cbq_id = cJSON_GetObjectItem(cbq, "id");
                cJSON *cbq_data = cJSON_GetObjectItem(cbq, "data");
                cJSON *cbq_msg = cJSON_GetObjectItem(cbq, "message");
                if (cJSON_IsString(cbq_id) && cJSON_IsString(cbq_data) && cbq_msg)
                {
                    cJSON *cbq_chat_id = cJSON_GetObjectItem(
                        cJSON_GetObjectItem(cbq_msg, "chat"), "id");
                    cJSON *cbq_mid = cJSON_GetObjectItem(cbq_msg, "message_id");
                    if (cJSON_IsNumber(cbq_chat_id) && cJSON_IsNumber(cbq_mid))
                    {
                        int64_t cb_chat_id = (int64_t)cbq_chat_id->valuedouble;
                        int64_t cb_msg_id = (int64_t)cbq_mid->valuedouble;
                        if (s_chat_id != 0 && cb_chat_id != s_chat_id)
                        {
                            ESP_LOGW(TAG, "Ignored callback from chat %lld", cb_chat_id);
                        }
                        else
                        {
                            ESP_LOGI(TAG,
                                     "Callback from %lld: %s",
                                     cb_chat_id,
                                     cbq_data->valuestring);
                            dispatch_callback(cb_chat_id,
                                              cb_msg_id,
                                              cbq_id->valuestring,
                                              cbq_data->valuestring);
                        }
                    }
                }
            }
        }

        cJSON_Delete(resp);
    }
}

/* ── public API ───────────────────────────────────────────────────────── */

void telegram_bot_init (void)
{
    s_chat_id = strtoll(CONFIG_TELEGRAM_CHAT_ID, NULL, 10);

    s_outbox = xQueueCreate(OUTBOX_DEPTH, sizeof(outbox_msg_t));
    if (s_outbox)
        xTaskCreate(sender_task, "tg_send", SENDER_STACK, NULL, 5, NULL);
    else
        ESP_LOGE(TAG, "Failed to create outbox queue — sends will run inline");

    ESP_LOGI(TAG, "Bot init — chat_id=%lld", s_chat_id);
}

void telegram_bot_set_startup_message (const char *text)
{
    strlcpy(s_startup_msg, text, sizeof(s_startup_msg));
}

void telegram_bot_register_command (const char *command,
                                    const char *description,
                                    bot_cmd_handler_t handler)
{
    if (s_cmd_count >= MAX_COMMANDS)
    {
        ESP_LOGW(TAG, "Command table full, cannot register %s", command);
        return;
    }
    s_commands[s_cmd_count++] =
        (bot_command_t){.command = command, .description = description, .handler = handler};
    ESP_LOGI(TAG, "Registered %s", command);
}

void telegram_bot_start (void)
{
    if (strlen(CONFIG_TELEGRAM_BOT_TOKEN) == 0)
    {
        ESP_LOGW(TAG, "No bot token configured — Telegram disabled");
        return;
    }
    xTaskCreate(poll_task, "tg_poll", 10240, NULL, 5, &s_poll_task);
}

void telegram_bot_register_callback (const char *prefix, bot_callback_handler_t handler)
{
    if (s_cb_count >= MAX_CALLBACKS)
    {
        ESP_LOGW(TAG, "Callback table full, cannot register prefix '%s'", prefix);
        return;
    }
    s_callbacks[s_cb_count++] = (callback_entry_t){.prefix = prefix, .handler = handler};
    ESP_LOGI(TAG, "Registered callback prefix '%s'", prefix);
}

/* Perform the actual sendMessage HTTPS call. Runs only on the sender task
   (or the poll task), both of which have enough stack for the TLS handshake.
   Returns false if the API call did not come back with a parseable reply. */
static bool send_message_sync (int64_t chat_id, const char *text)
{
    cJSON *body = cJSON_CreateObject();
    cJSON_AddNumberToObject(body, "chat_id", (double)chat_id);
    cJSON_AddStringToObject(body, "text", text);

    char *json = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);

    cJSON *resp = api_call("sendMessage", json, 10000);
    free(json);
    if (!resp)
        return false;

    cJSON_Delete(resp);
    return true;
}

/* Drains the outbox, performing each TLS send on its own generous stack.

   Unlike the poll client, a send always opens a fresh connection, so it needs a
   contiguous block for the TLS record buffers — which makes it the first thing
   to fail as the heap tightens, and losing sends means losing remote control of
   the device. Retry once, after a pause: if the block was simply in use by the
   poll client's in-flight record, it will be back by then. */
#define SEND_ATTEMPTS 2

static void sender_task (void *arg)
{
    (void)arg;
    outbox_msg_t m;
    while (1)
    {
        if (xQueueReceive(s_outbox, &m, portMAX_DELAY) != pdTRUE)
            continue;

        for (int attempt = 1; attempt <= SEND_ATTEMPTS; attempt++)
        {
            size_t block = heap_caps_get_largest_free_block(MALLOC_CAP_8BIT);
            if (block < SEND_MIN_BLOCK)
                ESP_LOGW(TAG, "send: largest free block %u — handshake may fail", (unsigned)block);

            if (send_message_sync(m.chat_id, m.text))
                break;

            if (attempt < SEND_ATTEMPTS)
            {
                ESP_LOGW(TAG, "send failed, retrying in %d ms", SEND_RETRY_MS);
                vTaskDelay(pdMS_TO_TICKS(SEND_RETRY_MS));
            }
            else
            {
                log_heap("send-failed");
                ESP_LOGE(TAG, "send dropped after %d attempts", SEND_ATTEMPTS);
            }
        }

        free(m.text);
        __atomic_sub_fetch(&s_outbox_pending, 1, __ATOMIC_SEQ_CST);
    }
}

void telegram_bot_send_message (int64_t chat_id, const char *text)
{
    if (!text)
        return;

    /* Before the sender task exists (early boot) send inline — only reached
       from the app_main call chain, never from a small-stack context. */
    if (!s_outbox)
    {
        send_message_sync(chat_id, text);
        return;
    }

    outbox_msg_t m = {.chat_id = chat_id, .text = strndup(text, OUTBOX_TEXT_CAP)};
    if (!m.text)
    {
        ESP_LOGW(TAG, "outbox: strndup failed, dropping message");
        return;
    }
    __atomic_add_fetch(&s_outbox_pending, 1, __ATOMIC_SEQ_CST);
    if (xQueueSend(s_outbox, &m, 0) != pdTRUE)
    {
        ESP_LOGW(TAG, "outbox full, dropping message");
        __atomic_sub_fetch(&s_outbox_pending, 1, __ATOMIC_SEQ_CST);
        free(m.text);
    }
}

/* Block until all queued/in-flight messages have been sent, or |timeout_ms|
   elapses. Returns true if the outbox drained. Call before esp_restart() so
   confirmations aren't lost. Must not be called from the sender task itself. */
bool telegram_bot_flush (int timeout_ms)
{
    int waited = 0;
    while (__atomic_load_n(&s_outbox_pending, __ATOMIC_SEQ_CST) > 0)
    {
        if (waited >= timeout_ms)
            return false;
        vTaskDelay(pdMS_TO_TICKS(50));
        waited += 50;
    }
    return true;
}

void telegram_bot_send_message_kb (int64_t chat_id, const char *text, const char *keyboard_json)
{
    cJSON *body = cJSON_CreateObject();
    cJSON_AddNumberToObject(body, "chat_id", (double)chat_id);
    cJSON_AddStringToObject(body, "text", text);
    if (keyboard_json)
    {
        cJSON *kb = cJSON_Parse(keyboard_json);
        if (kb)
            cJSON_AddItemToObject(body, "reply_markup", kb);
    }

    char *json = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);

    cJSON *resp = api_call("sendMessage", json, 10000);
    if (resp)
    {
        cJSON_Delete(resp);
    }
    free(json);
}

void telegram_bot_edit_message (int64_t chat_id,
                                int64_t message_id,
                                const char *text,
                                const char *keyboard_json)
{
    cJSON *body = cJSON_CreateObject();
    cJSON_AddNumberToObject(body, "chat_id", (double)chat_id);
    cJSON_AddNumberToObject(body, "message_id", (double)message_id);
    cJSON_AddStringToObject(body, "text", text);
    if (keyboard_json)
    {
        cJSON *kb = cJSON_Parse(keyboard_json);
        if (kb)
            cJSON_AddItemToObject(body, "reply_markup", kb);
    }

    char *json = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);

    cJSON *resp = api_call("editMessageText", json, 10000);
    if (resp)
    {
        cJSON_Delete(resp);
    }
    free(json);
}

void telegram_bot_ack_answer (const char *callback_query_id)
{
    cJSON *body = cJSON_CreateObject();
    cJSON_AddStringToObject(body, "callback_query_id", callback_query_id);

    char *json = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);

    cJSON *resp = api_call("answerCallbackQuery", json, 5000);
    if (resp)
    {
        cJSON_Delete(resp);
    }
    free(json);
}

void telegram_bot_delete_message (int64_t chat_id, int64_t message_id)
{
    cJSON *body = cJSON_CreateObject();
    cJSON_AddNumberToObject(body, "chat_id", (double)chat_id);
    cJSON_AddNumberToObject(body, "message_id", (double)message_id);

    char *json = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);

    cJSON *resp = api_call("deleteMessage", json, 5000);
    if (resp)
    {
        cJSON_Delete(resp);
    }
    free(json);
}

int64_t telegram_bot_send_force_reply (int64_t chat_id, const char *prompt)
{
    cJSON *body = cJSON_CreateObject();
    cJSON_AddNumberToObject(body, "chat_id", (double)chat_id);
    cJSON_AddStringToObject(body, "text", prompt);

    cJSON *markup = cJSON_CreateObject();
    cJSON_AddTrueToObject(markup, "force_reply");
    /* No "selective": it only targets users @mentioned in the text or the
       sender of a message being replied to. This prompt is neither, so in a
       group chat selective would target nobody and the reply bar would never
       open. Omitting it forces the prompt for everyone, which is what the
       /addjob and /settarget flows need. */
    cJSON_AddItemToObject(body, "reply_markup", markup);

    char *json = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);

    cJSON *resp = api_call("sendMessage", json, 10000);
    free(json);

    int64_t msg_id = -1;
    if (resp)
    {
        cJSON *result = cJSON_GetObjectItem(resp, "result");
        if (result)
        {
            cJSON *mid = cJSON_GetObjectItem(result, "message_id");
            if (mid)
                msg_id = (int64_t)mid->valuedouble;
        }
        cJSON_Delete(resp);
    }
    return msg_id;
}

void telegram_bot_set_pending_reply (int64_t chat_id,
                                     int64_t prompt_message_id,
                                     const char *command)
{
    s_pending.chat_id = chat_id;
    s_pending.message_id = prompt_message_id;
    strlcpy(s_pending.command, command, sizeof(s_pending.command));
    ESP_LOGI(TAG,
             "Pending reply set: chat=%lld msg=%lld cmd=%s",
             chat_id,
             prompt_message_id,
             command);
}

void telegram_bot_send_default (const char *text)
{
    telegram_bot_send_message(s_chat_id, text);
}

void telegram_bot_dispatch_cmd (const char *command_line)
{
    dispatch_command(s_chat_id, command_line);
}

int telegram_bot_get_commands (const bot_command_t **out)
{
    *out = s_commands;
    return s_cmd_count;
}

int64_t telegram_bot_get_chat_id (void)
{
    return s_chat_id;
}
