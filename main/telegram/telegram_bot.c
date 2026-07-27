#include "telegram_bot.h"
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_heap_caps.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "esp_system.h"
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
#define NVS_KEY_SILENT  "silentboot"

/* Retry pacing and the self-heal threshold for the poll loop. Heap
   fragmentation is not recoverable in place — once no contiguous block large
   enough for a TLS session is left, every retry fails identically forever — so
   a reboot is the only exit. The threshold is deliberately long (~15 min of
   uninterrupted failure) to keep this from firing on ordinary network blips. */
#define POLL_RETRY_MS     5000
#define POLL_FAIL_REBOOT  180
#define POLL_FAIL_RECYCLE 12 /* rebuild the client every Nth failure */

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

/* Execute a request already prepared on |client| and parse the collected body.
   The handle is left open on success so keep-alive can carry the next request;
   on a transport error the socket is closed so the next attempt redials.
   Returns parsed JSON (caller must cJSON_Delete) or NULL. */
static cJSON *api_run (esp_http_client_handle_t client, resp_buf_t *resp, const char *method)
{
    resp->len = 0;
    resp->buf[0] = '\0';

    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);

    if (err != ESP_OK)
    {
        /* Report both numbers: a healthy total with a small largest block is
           fragmentation, both small is a leak. They fail identically otherwise. */
        ESP_LOGE(TAG,
                 "HTTP %s err 0x%x (status=%d, free=%u largest=%u, body=%.120s)",
                 method,
                 err,
                 status,
                 (unsigned)esp_get_free_heap_size(),
                 (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT),
                 resp->buf);
        esp_http_client_close(client);
        return NULL;
    }
    if (status != 200)
    {
        ESP_LOGE(TAG, "API %s status %d: %.120s", method, status, resp->buf);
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
   A reboot is the only way out of a fragmented heap, but it should be rare and
   quiet: the boot status message is a signal that something happened, and a
   self-heal restart would drown it in noise. Leave a one-shot NVS flag so the
   next boot suppresses that message; an ordinary power cycle or /reboot still
   reports as usual. */

static bool take_silent_boot_flag (void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK)
        return false;

    uint8_t silent = 0;
    nvs_get_u8(h, NVS_KEY_SILENT, &silent); /* stays 0 if key absent */
    if (silent)
    {
        nvs_erase_key(h, NVS_KEY_SILENT);
        nvs_commit(h);
    }
    nvs_close(h);
    return silent != 0;
}

static void self_heal_restart (void)
{
    ESP_LOGE(TAG,
             "getUpdates failed %d times consecutively (free=%u largest=%u) — restarting",
             POLL_FAIL_REBOOT,
             (unsigned)esp_get_free_heap_size(),
             (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_8BIT));

    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) == ESP_OK)
    {
        nvs_set_u8(h, NVS_KEY_SILENT, 1);
        nvs_commit(h);
        nvs_close(h);
    }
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
    const int http_timeout = (poll_s + 5) * 1000;

    ESP_LOGI(TAG, "Long-polling started (timeout=%ds)", poll_s);

    /* emit the one-shot boot/reset status — queued to the sender task, which
       owns the TLS handshake that app_main's stack could not accommodate */
    if (s_startup_msg[0] != '\0')
    {
        if (take_silent_boot_flag())
            ESP_LOGI(TAG, "Self-heal restart — suppressing the boot status message");
        else
            telegram_bot_send_default(s_startup_msg);
        s_startup_msg[0] = '\0';
    }

    int fails = 0;

    while (1)
    {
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
        if (!resp || !cJSON_IsTrue(cJSON_GetObjectItem(resp, "ok")))
        {
            if (resp)
            {
                ESP_LOGW(TAG, "getUpdates ok=false");
                cJSON_Delete(resp);
            }

            if (++fails % POLL_FAIL_RECYCLE == 0)
                poll_client_destroy(); /* shed any wedged transport state */
            if (fails >= POLL_FAIL_REBOOT && wifi_is_associated())
                self_heal_restart();

            vTaskDelay(pdMS_TO_TICKS(POLL_RETRY_MS));
            continue;
        }
        fails = 0;

        cJSON *result = cJSON_GetObjectItem(resp, "result");
        cJSON *update;
        cJSON_ArrayForEach(update, result)
        {
            cJSON *uid = cJSON_GetObjectItem(update, "update_id");
            if (uid)
            {
                int64_t id = (int64_t)uid->valuedouble;
                if (id >= offset)
                {
                    offset = id + 1;
                    save_offset(offset);
                }
            }

            /* ── text message ─────────────────────────────────────────── */
            cJSON *msg = cJSON_GetObjectItem(update, "message");
            if (msg)
            {
                cJSON *chat = cJSON_GetObjectItem(msg, "chat");
                cJSON *text = cJSON_GetObjectItem(msg, "text");
                if (chat && text)
                {
                    int64_t chat_id = (int64_t)cJSON_GetObjectItem(chat, "id")->valuedouble;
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
                if (cbq_id && cbq_data && cbq_msg)
                {
                    cJSON *cbq_chat = cJSON_GetObjectItem(cbq_msg, "chat");
                    cJSON *cbq_mid = cJSON_GetObjectItem(cbq_msg, "message_id");
                    if (cbq_chat && cbq_mid)
                    {
                        int64_t cb_chat_id =
                            (int64_t)cJSON_GetObjectItem(cbq_chat, "id")->valuedouble;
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
   (or the poll task), both of which have enough stack for the TLS handshake. */
static void send_message_sync (int64_t chat_id, const char *text)
{
    cJSON *body = cJSON_CreateObject();
    cJSON_AddNumberToObject(body, "chat_id", (double)chat_id);
    cJSON_AddStringToObject(body, "text", text);

    char *json = cJSON_PrintUnformatted(body);
    cJSON_Delete(body);

    cJSON *resp = api_call("sendMessage", json, 10000);
    if (resp)
        cJSON_Delete(resp);
    free(json);
}

/* Drains the outbox, performing each TLS send on its own generous stack. */
static void sender_task (void *arg)
{
    (void)arg;
    outbox_msg_t m;
    while (1)
    {
        if (xQueueReceive(s_outbox, &m, portMAX_DELAY) == pdTRUE)
        {
            send_message_sync(m.chat_id, m.text);
            free(m.text);
            __atomic_sub_fetch(&s_outbox_pending, 1, __ATOMIC_SEQ_CST);
        }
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
        cJSON_Delete(resp);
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
        cJSON_Delete(resp);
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
        cJSON_Delete(resp);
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
        cJSON_Delete(resp);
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
