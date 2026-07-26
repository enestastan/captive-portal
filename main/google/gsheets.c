#include "gsheets.h"

#include "esp_log.h"
#include "google_auth.h"
#include "net/https_client.h"
#include <ctype.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

#define TAG      "gsheets"
#define API_BASE "https://sheets.googleapis.com/v4/spreadsheets/" CONFIG_GOOGLE_SPREADSHEET_ID
#define URL_CAP  1024

/* Sheets serial dates count from 1899-12-30; Unix time counts from 1970-01-01. */
#define SERIAL_EPOCH_OFFSET 25569

/* ── request plumbing ─────────────────────────────────────────────────── */

/* Issue an authorised request, retrying once after re-authenticating so an
   expired-but-not-yet-stale cached token doesn't surface as a user error. */
static esp_err_t api_request (const char *url,
                              esp_http_client_method_t method,
                              const char *body,
                              cJSON **out)
{
    for (int attempt = 0; attempt < 2; attempt++)
    {
        const char *token = NULL;
        esp_err_t err = google_auth_get_token(&token);
        if (err != ESP_OK)
            return err;

        https_req_t req = {
            .url = url,
            .method = method,
            .body = body,
            .bearer = token,
            .timeout_ms = 20000,
        };

        char *resp = NULL;
        int status = 0;
        err = https_perform(&req, &resp, &status);
        if (err != ESP_OK)
            return err;

        if (status == 401 && attempt == 0)
        {
            ESP_LOGW(TAG, "401 — refreshing access token");
            google_auth_invalidate();
            free(resp);
            continue;
        }

        if (status < 200 || status >= 300)
        {
            ESP_LOGE(TAG, "HTTP %d: %.200s", status, resp);
            free(resp);
            return (status == 403) ? ESP_ERR_NOT_ALLOWED : ESP_FAIL;
        }

        if (out)
        {
            *out = cJSON_Parse(resp);
            free(resp);
            return *out ? ESP_OK : ESP_FAIL;
        }

        free(resp);
        return ESP_OK;
    }

    return ESP_FAIL;
}

/* ── reading ──────────────────────────────────────────────────────────── */

esp_err_t gsheets_batch_get (const char *const *ranges,
                             int n,
                             gsheets_render_t render,
                             cJSON **out)
{
    if (!ranges || n <= 0 || !out)
        return ESP_ERR_INVALID_ARG;

    char *url = malloc(URL_CAP);
    if (!url)
        return ESP_ERR_NO_MEM;

    int off = snprintf(url, URL_CAP, API_BASE "/values:batchGet?valueRenderOption=%s",
                       render == GSHEETS_FORMATTED ? "FORMATTED_VALUE" : "UNFORMATTED_VALUE");

    for (int i = 0; i < n; i++)
    {
        /* sheet names carry spaces and non-ASCII ("Kredi Kartları"), and every
           range carries '!' — all must be percent-encoded */
        char enc[192];
        if (!https_url_encode(ranges[i], enc, sizeof(enc)))
        {
            ESP_LOGE(TAG, "range too long to encode: %s", ranges[i]);
            free(url);
            return ESP_ERR_INVALID_ARG;
        }
        off += snprintf(url + off, URL_CAP - off, "&ranges=%s", enc);
        if (off >= URL_CAP)
        {
            ESP_LOGE(TAG, "URL overflow (%d ranges)", n);
            free(url);
            return ESP_ERR_INVALID_SIZE;
        }
    }

    esp_err_t err = api_request(url, HTTP_METHOD_GET, NULL, out);
    free(url);
    return err;
}

cJSON *gsheets_values (cJSON *response, int index)
{
    cJSON *vr = cJSON_GetObjectItem(response, "valueRanges");
    if (!cJSON_IsArray(vr))
        return NULL;
    cJSON *item = cJSON_GetArrayItem(vr, index);
    if (!item)
        return NULL;
    cJSON *values = cJSON_GetObjectItem(item, "values");
    return cJSON_IsArray(values) ? values : NULL;
}

static cJSON *cell_at (cJSON *values, int row, int col)
{
    cJSON *r = cJSON_GetArrayItem(values, row);
    if (!cJSON_IsArray(r))
        return NULL;
    return cJSON_GetArrayItem(r, col);
}

const char *gsheets_cell_str (cJSON *values, int row, int col)
{
    cJSON *c = cell_at(values, row, col);
    return cJSON_IsString(c) ? c->valuestring : NULL;
}

double gsheets_cell_num (cJSON *values, int row, int col, bool *ok)
{
    cJSON *c = cell_at(values, row, col);
    if (!cJSON_IsNumber(c))
    {
        if (ok)
            *ok = false;
        return 0.0;
    }
    if (ok)
        *ok = true;
    return c->valuedouble;
}

esp_err_t gsheets_get_cell (const char *range, gsheets_render_t render, char *out, size_t cap)
{
    if (!range || !out || cap == 0)
        return ESP_ERR_INVALID_ARG;

    cJSON *resp = NULL;
    esp_err_t err = gsheets_batch_get(&range, 1, render, &resp);
    if (err != ESP_OK)
        return err;

    const char *v = gsheets_cell_str(gsheets_values(resp, 0), 0, 0);
    if (v)
        strlcpy(out, v, cap);
    else
        out[0] = '\0';

    cJSON_Delete(resp);
    return v ? ESP_OK : ESP_ERR_NOT_FOUND;
}

/* ── writing ──────────────────────────────────────────────────────────── */

esp_err_t gsheets_batch_update (const gsheets_cell_t *cells, int n)
{
    if (!cells || n <= 0)
        return ESP_ERR_INVALID_ARG;

    cJSON *root = cJSON_CreateObject();
    if (!root)
        return ESP_ERR_NO_MEM;

    /* RAW rather than USER_ENTERED: the spreadsheet is Turkish-locale, so
       USER_ENTERED would reinterpret "1234.56" against a comma decimal
       separator. RAW with a JSON number stores exactly what we computed. */
    cJSON_AddStringToObject(root, "valueInputOption", "RAW");
    cJSON *data = cJSON_AddArrayToObject(root, "data");

    for (int i = 0; i < n; i++)
    {
        cJSON *entry = cJSON_CreateObject();
        cJSON_AddStringToObject(entry, "range", cells[i].range);

        cJSON *row = cJSON_CreateArray();
        cJSON_AddItemToArray(row,
                             cells[i].numeric ? cJSON_CreateNumber(atof(cells[i].value))
                                              : cJSON_CreateString(cells[i].value));
        cJSON *values = cJSON_CreateArray();
        cJSON_AddItemToArray(values, row);
        cJSON_AddItemToObject(entry, "values", values);

        cJSON_AddItemToArray(data, entry);
    }

    char *body = cJSON_PrintUnformatted(root);
    cJSON_Delete(root);
    if (!body)
        return ESP_ERR_NO_MEM;

    esp_err_t err = api_request(API_BASE "/values:batchUpdate", HTTP_METHOD_POST, body, NULL);
    free(body);

    if (err == ESP_ERR_NOT_ALLOWED)
        ESP_LOGE(TAG,
                 "Write refused — share the spreadsheet with %s as an Editor",
                 CONFIG_GOOGLE_SA_CLIENT_EMAIL);

    return err;
}

esp_err_t gsheets_set_cell (const char *range, const char *value, bool numeric)
{
    gsheets_cell_t cell = {.range = range, .value = value, .numeric = numeric};
    return gsheets_batch_update(&cell, 1);
}

/* ── sheet helpers ────────────────────────────────────────────────────── */

void gsheets_serial_to_ymd (double serial, int *year, int *month, int *day)
{
    /* days since 1970-01-01, then Howard Hinnant's civil_from_days */
    long z = (long)floor(serial) - SERIAL_EPOCH_OFFSET;
    z += 719468;

    long era = (z >= 0 ? z : z - 146096) / 146097;
    unsigned long doe = (unsigned long)(z - era * 146097);
    unsigned long yoe = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
    long y = (long)yoe + era * 400;
    unsigned long doy = doe - (365 * yoe + yoe / 4 - yoe / 100);
    unsigned long mp = (5 * doy + 2) / 153;
    unsigned long d = doy - (153 * mp + 2) / 5 + 1;
    unsigned long m = mp + (mp < 10 ? 3 : -9);
    if (m <= 2)
        y++;

    if (year)
        *year = (int)y;
    if (month)
        *month = (int)m;
    if (day)
        *day = (int)d;
}

void gsheets_col_letters (int col, char *out, size_t cap)
{
    char tmp[8];
    int n = 0;
    while (col > 0 && n < (int)sizeof(tmp))
    {
        int rem = (col - 1) % 26;
        tmp[n++] = (char)('A' + rem);
        col = (col - 1) / 26;
    }

    size_t o = 0;
    while (n > 0 && o + 1 < cap)
        out[o++] = tmp[--n];
    out[o] = '\0';
}

/* trim leading/trailing ASCII whitespace in place */
static char *trim (char *s)
{
    while (*s && isspace((unsigned char)*s))
        s++;
    char *end = s + strlen(s);
    while (end > s && isspace((unsigned char)end[-1]))
        *--end = '\0';
    return s;
}

esp_err_t gsheets_column_by_name (const char *sheet, const char *name, int *out_col)
{
    if (!sheet || !name || !out_col)
        return ESP_ERR_INVALID_ARG;

    char range[128];
    snprintf(range, sizeof(range), "%s!1:1", sheet);

    const char *ranges[] = {range};
    cJSON *resp = NULL;
    esp_err_t err = gsheets_batch_get(ranges, 1, GSHEETS_FORMATTED, &resp);
    if (err != ESP_OK)
        return err;

    cJSON *values = gsheets_values(resp, 0);
    cJSON *header = values ? cJSON_GetArrayItem(values, 0) : NULL;

    err = ESP_ERR_NOT_FOUND;
    int col = 0;
    cJSON *item;
    cJSON_ArrayForEach(item, header)
    {
        col++;
        if (!cJSON_IsString(item))
            continue;

        char buf[64];
        strlcpy(buf, item->valuestring, sizeof(buf));
        if (strcasecmp(trim(buf), name) == 0)
        {
            *out_col = col;
            err = ESP_OK;
            break;
        }
    }

    cJSON_Delete(resp);

    if (err != ESP_OK)
        ESP_LOGE(TAG, "column '%s' not found in '%s'", name, sheet);

    return err;
}

esp_err_t gsheets_init (void)
{
    return google_auth_init();
}
