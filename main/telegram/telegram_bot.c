#include "telegram_bot.h"
#include "cJSON.h"
#include "esp_crt_bundle.h"
#include "esp_http_client.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include <stdlib.h>
#include <string.h>

#define TAG          "telegram"
#define MAX_COMMANDS 32
#define RESP_BUF_CAP 4096
#define API_URL_FMT  "https://api.telegram.org/bot%s/%s"
#define NVS_NS       "telegram"
#define NVS_KEY_OFF  "offset"

static bot_command_t s_commands[MAX_COMMANDS];
static int s_cmd_count = 0;
static int64_t s_chat_id = 0;
static TaskHandle_t s_poll_task = NULL;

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

/* Call a Telegram Bot API method.  Returns parsed JSON (caller must
   cJSON_Delete) or NULL on error.  |body| non-NULL → POST with JSON. */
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

    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);

    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "HTTP %s err 0x%x (status=%d, body=%.120s)", method, err, status, buf);
        free(buf);
        return NULL;
    }
    if (status != 200)
    {
        ESP_LOGE(TAG, "API %s status %d: %.120s", method, status, buf);
        free(buf);
        return NULL;
    }

    cJSON *json = cJSON_Parse(buf);
    free(buf);
    return json;
}

/* ── command dispatch ─────────────────────────────────────────────────── */

static void dispatch (int64_t chat_id, const char *text)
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

/* ── long-polling task ────────────────────────────────────────────────── */

static void poll_task (void *arg)
{
    int64_t offset = load_offset();
    char method[256];
    const int poll_s = CONFIG_TELEGRAM_POLL_TIMEOUT;
    const int http_timeout = (poll_s + 5) * 1000;

    ESP_LOGI(TAG, "Long-polling started (timeout=%ds)", poll_s);

    while (1)
    {
        snprintf(method,
                 sizeof(method),
                 "getUpdates?offset=%lld&timeout=%d&limit=5",
                 offset,
                 poll_s);

        cJSON *resp = api_call(method, NULL, http_timeout);
        if (!resp)
        {
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }

        if (!cJSON_IsTrue(cJSON_GetObjectItem(resp, "ok")))
        {
            ESP_LOGW(TAG, "getUpdates ok=false");
            cJSON_Delete(resp);
            vTaskDelay(pdMS_TO_TICKS(5000));
            continue;
        }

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

            cJSON *msg = cJSON_GetObjectItem(update, "message");
            if (!msg)
                continue;
            cJSON *chat = cJSON_GetObjectItem(msg, "chat");
            cJSON *text = cJSON_GetObjectItem(msg, "text");
            if (!chat || !text)
                continue;

            int64_t chat_id = (int64_t)cJSON_GetObjectItem(chat, "id")->valuedouble;

            /* authorisation check */
            if (s_chat_id != 0 && chat_id != s_chat_id)
            {
                ESP_LOGW(TAG, "Ignored chat %lld (authorised: %lld)", chat_id, s_chat_id);
                continue;
            }

            ESP_LOGI(TAG, "Msg from %lld: %s", chat_id, text->valuestring);
            dispatch(chat_id, text->valuestring);
        }

        cJSON_Delete(resp);
    }
}

/* ── public API ───────────────────────────────────────────────────────── */

void telegram_bot_init (void)
{
    s_chat_id = strtoll(CONFIG_TELEGRAM_CHAT_ID, NULL, 10);
    ESP_LOGI(TAG, "Bot init — chat_id=%lld", s_chat_id);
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

void telegram_bot_send_message (int64_t chat_id, const char *text)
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

void telegram_bot_send_default (const char *text)
{
    telegram_bot_send_message(s_chat_id, text);
}

void telegram_bot_dispatch (const char *command_line)
{
    dispatch(s_chat_id, command_line);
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
