#pragma once

#include "esp_err.h"
#include "esp_http_client.h"
#include <stdbool.h>
#include <stddef.h>

/* Small HTTPS helper shared by the Google API and metal-price clients.
   Unlike the Telegram client's fixed 4 KB buffer, the response is collected
   into a heap buffer that grows as data arrives — OAuth access tokens and
   Sheets responses vary widely in size. */

typedef struct
{
    const char *url;
    esp_http_client_method_t method; /* HTTP_METHOD_GET / HTTP_METHOD_POST     */
    const char *body;                /* NULL for GET                           */
    size_t body_len;                 /* 0 → strlen(body)                       */
    const char *content_type;        /* defaults to "application/json"         */
    const char *bearer;              /* OAuth token, without the "Bearer " prefix */
    int timeout_ms;                  /* 0 → 15000                              */
    size_t max_resp;                 /* 0 → 16384; body is truncated past this */
} https_req_t;

/* Perform the request.  On ESP_OK, |*out_body| is a NUL-terminated heap buffer
   the caller must free() and |*out_status| holds the HTTP status code.  A
   non-2xx status is still ESP_OK — inspect |*out_status|.  Both out pointers
   may be NULL if the caller does not need them. */
esp_err_t https_perform (const https_req_t *req, char **out_body, int *out_status);

/* Percent-encode |in| into |out| using the RFC 3986 unreserved set.  Needed
   because Sheets A1 ranges carry '!' and UTF-8 sheet names ("Kredi Kartları").
   Returns false if |out| is too small. */
bool https_url_encode (const char *in, char *out, size_t cap);
