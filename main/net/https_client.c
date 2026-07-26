#include "https_client.h"

#include "esp_crt_bundle.h"
#include "esp_log.h"
#include <stdlib.h>
#include <string.h>

#define TAG              "https"
#define DEFAULT_TIMEOUT  15000
#define DEFAULT_MAX_RESP 16384
#define INITIAL_CAP      1024

typedef struct
{
    char *buf;
    size_t len;
    size_t cap;
    size_t max;
    bool truncated;
} growbuf_t;

static void growbuf_append (growbuf_t *g, const char *data, size_t len)
{
    if (g->len + len > g->max)
    {
        len = (g->len < g->max) ? g->max - g->len : 0;
        g->truncated = true;
    }
    if (len == 0)
        return;

    if (g->len + len + 1 > g->cap)
    {
        size_t cap = g->cap ? g->cap : INITIAL_CAP;
        while (cap < g->len + len + 1)
            cap *= 2;
        char *nb = realloc(g->buf, cap);
        if (!nb)
        {
            g->truncated = true;
            return;
        }
        g->buf = nb;
        g->cap = cap;
    }

    memcpy(g->buf + g->len, data, len);
    g->len += len;
    g->buf[g->len] = '\0';
}

static esp_err_t event_cb (esp_http_client_event_t *evt)
{
    if (evt->event_id == HTTP_EVENT_ON_DATA && evt->user_data)
        growbuf_append((growbuf_t *)evt->user_data, evt->data, evt->data_len);
    return ESP_OK;
}

esp_err_t https_perform (const https_req_t *req, char **out_body, int *out_status)
{
    if (!req || !req->url)
        return ESP_ERR_INVALID_ARG;

    growbuf_t g = {.max = req->max_resp ? req->max_resp : DEFAULT_MAX_RESP};

    esp_http_client_config_t cfg = {
        .url = req->url,
        .method = req->method,
        .crt_bundle_attach = esp_crt_bundle_attach,
        .timeout_ms = req->timeout_ms ? req->timeout_ms : DEFAULT_TIMEOUT,
        .event_handler = event_cb,
        .user_data = &g,
        .buffer_size = 2048,
        .buffer_size_tx = 2048,
    };

    esp_http_client_handle_t client = esp_http_client_init(&cfg);
    if (!client)
        return ESP_ERR_NO_MEM;

    if (req->bearer)
    {
        /* tokens run ~1 KB, so build the header on the heap rather than the stack */
        size_t hlen = strlen(req->bearer) + 8;
        char *hdr = malloc(hlen);
        if (!hdr)
        {
            esp_http_client_cleanup(client);
            return ESP_ERR_NO_MEM;
        }
        snprintf(hdr, hlen, "Bearer %s", req->bearer);
        esp_http_client_set_header(client, "Authorization", hdr);
        free(hdr);
    }

    if (req->body)
    {
        esp_http_client_set_header(client,
                                   "Content-Type",
                                   req->content_type ? req->content_type : "application/json");
        esp_http_client_set_post_field(client,
                                       req->body,
                                       req->body_len ? (int)req->body_len
                                                     : (int)strlen(req->body));
    }

    esp_err_t err = esp_http_client_perform(client);
    int status = esp_http_client_get_status_code(client);
    esp_http_client_cleanup(client);

    if (err != ESP_OK)
    {
        ESP_LOGE(TAG, "%s failed: %s (status=%d)", req->url, esp_err_to_name(err), status);
        free(g.buf);
        return err;
    }

    if (g.truncated)
        ESP_LOGW(TAG, "response truncated at %u bytes", (unsigned)g.len);

    if (out_status)
        *out_status = status;

    if (out_body)
    {
        /* guarantee a valid NUL-terminated string even on an empty body */
        if (!g.buf)
        {
            g.buf = calloc(1, 1);
            if (!g.buf)
                return ESP_ERR_NO_MEM;
        }
        *out_body = g.buf;
    }
    else
    {
        free(g.buf);
    }

    return ESP_OK;
}

bool https_url_encode (const char *in, char *out, size_t cap)
{
    static const char HEX[] = "0123456789ABCDEF";
    size_t o = 0;

    for (const unsigned char *p = (const unsigned char *)in; *p; p++)
    {
        bool unreserved = (*p >= 'A' && *p <= 'Z') || (*p >= 'a' && *p <= 'z') ||
                          (*p >= '0' && *p <= '9') || *p == '-' || *p == '_' || *p == '.' ||
                          *p == '~';
        if (unreserved)
        {
            if (o + 2 > cap)
                return false;
            out[o++] = (char)*p;
        }
        else
        {
            if (o + 4 > cap)
                return false;
            out[o++] = '%';
            out[o++] = HEX[*p >> 4];
            out[o++] = HEX[*p & 0x0F];
        }
    }

    if (o >= cap)
        return false;
    out[o] = '\0';
    return true;
}
