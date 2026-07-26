#include "google_auth.h"

#include "cJSON.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "mbedtls/base64.h"
#include "mbedtls/md.h"
#include "mbedtls/pk.h"
#include "net/https_client.h"
#include "psa/crypto.h"
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define TAG          "gauth"
#define TOKEN_URL    "https://oauth2.googleapis.com/token"
#define JWT_LIFETIME 3600 /* seconds; Google caps the assertion at 1 h */
#define RENEW_MARGIN 120  /* refresh this long before the token expires  */
#define SIG_MAX      512  /* RSA-2048 produces 256 B; 512 leaves headroom */

/* PEM private key embedded by main/CMakeLists.txt (TEXT → NUL-terminated) */
extern const uint8_t sa_key_pem_start[] asm("_binary_google_sa_key_pem_start");
extern const uint8_t sa_key_pem_end[] asm("_binary_google_sa_key_pem_end");

static SemaphoreHandle_t s_mutex;
static char *s_token = NULL;
static time_t s_token_expiry = 0;

/* ── base64url ────────────────────────────────────────────────────────── */

/* Standard base64 then the URL alphabet swap with padding stripped (RFC 7515).
   Returns a heap string the caller frees, or NULL. */
static char *b64url_encode (const unsigned char *in, size_t len)
{
    size_t olen = 0;
    mbedtls_base64_encode(NULL, 0, &olen, in, len); /* sizing call */

    char *out = malloc(olen + 1);
    if (!out)
        return NULL;

    if (mbedtls_base64_encode((unsigned char *)out, olen + 1, &olen, in, len) != 0)
    {
        free(out);
        return NULL;
    }

    size_t w = 0;
    for (size_t i = 0; i < olen; i++)
    {
        char c = out[i];
        if (c == '+')
            c = '-';
        else if (c == '/')
            c = '_';
        else if (c == '=')
            continue; /* padding is omitted in JWTs */
        out[w++] = c;
    }
    out[w] = '\0';
    return out;
}

/* ── JWT assembly ─────────────────────────────────────────────────────── */

/* Build a signed RS256 assertion.  Returns a heap string or NULL. */
static char *build_jwt (void)
{
    time_t now;
    time(&now);
    struct tm t;
    localtime_r(&now, &t);
    if (t.tm_year + 1900 < 2024)
    {
        ESP_LOGE(TAG, "Clock not synced — cannot mint a JWT");
        return NULL;
    }

    static const char header[] = "{\"alg\":\"RS256\",\"typ\":\"JWT\"}";
    char *h64 = b64url_encode((const unsigned char *)header, sizeof(header) - 1);
    if (!h64)
        return NULL;

    char claim[512];
    int clen = snprintf(claim,
                        sizeof(claim),
                        "{\"iss\":\"%s\",\"scope\":\"%s\",\"aud\":\"" TOKEN_URL
                        "\",\"iat\":%lld,\"exp\":%lld}",
                        CONFIG_GOOGLE_SA_CLIENT_EMAIL,
                        CONFIG_GOOGLE_SA_SCOPE,
                        (long long)now,
                        (long long)(now + JWT_LIFETIME));
    if (clen <= 0 || clen >= (int)sizeof(claim))
    {
        free(h64);
        return NULL;
    }

    char *c64 = b64url_encode((const unsigned char *)claim, clen);
    if (!c64)
    {
        free(h64);
        return NULL;
    }

    /* signing input is "<header>.<claim>" */
    size_t si_len = strlen(h64) + 1 + strlen(c64);
    char *signing_input = malloc(si_len + 1);
    if (!signing_input)
    {
        free(h64);
        free(c64);
        return NULL;
    }
    snprintf(signing_input, si_len + 1, "%s.%s", h64, c64);
    free(h64);
    free(c64);

    unsigned char hash[32];
    int rc = mbedtls_md(mbedtls_md_info_from_type(MBEDTLS_MD_SHA256),
                        (const unsigned char *)signing_input,
                        si_len,
                        hash);
    if (rc != 0)
    {
        ESP_LOGE(TAG, "sha256 failed: -0x%04x", -rc);
        free(signing_input);
        return NULL;
    }

    mbedtls_pk_context pk;
    mbedtls_pk_init(&pk);

    /* keylen must include the terminating NUL for PEM input */
    size_t key_len = strlen((const char *)sa_key_pem_start) + 1;
    rc = mbedtls_pk_parse_key(&pk, sa_key_pem_start, key_len, NULL, 0);
    if (rc != 0)
    {
        ESP_LOGE(TAG, "pk_parse_key failed: -0x%04x (is certs/google_sa_key.pem valid?)", -rc);
        mbedtls_pk_free(&pk);
        free(signing_input);
        return NULL;
    }

    unsigned char *sig = malloc(SIG_MAX);
    if (!sig)
    {
        mbedtls_pk_free(&pk);
        free(signing_input);
        return NULL;
    }

    size_t sig_len = 0;
    rc = mbedtls_pk_sign(&pk, MBEDTLS_MD_SHA256, hash, sizeof(hash), sig, SIG_MAX, &sig_len);
    mbedtls_pk_free(&pk);

    if (rc != 0)
    {
        ESP_LOGE(TAG, "pk_sign failed: -0x%04x", -rc);
        free(sig);
        free(signing_input);
        return NULL;
    }

    char *s64 = b64url_encode(sig, sig_len);
    free(sig);
    if (!s64)
    {
        free(signing_input);
        return NULL;
    }

    size_t jwt_len = si_len + 1 + strlen(s64);
    char *jwt = malloc(jwt_len + 1);
    if (jwt)
        snprintf(jwt, jwt_len + 1, "%s.%s", signing_input, s64);

    free(signing_input);
    free(s64);
    return jwt;
}

/* ── token exchange ───────────────────────────────────────────────────── */

static esp_err_t fetch_token (void)
{
    char *jwt = build_jwt();
    if (!jwt)
        return ESP_FAIL;

    /* the JWT is base64url, so it needs no further percent-encoding */
    static const char GRANT[] =
        "grant_type=urn%3Aietf%3Aparams%3Aoauth%3Agrant-type%3Ajwt-bearer&assertion=";
    size_t body_len = sizeof(GRANT) - 1 + strlen(jwt);
    char *body = malloc(body_len + 1);
    if (!body)
    {
        free(jwt);
        return ESP_ERR_NO_MEM;
    }
    snprintf(body, body_len + 1, "%s%s", GRANT, jwt);
    free(jwt);

    https_req_t req = {
        .url = TOKEN_URL,
        .method = HTTP_METHOD_POST,
        .body = body,
        .content_type = "application/x-www-form-urlencoded",
        .timeout_ms = 20000,
        .max_resp = 4096,
    };

    char *resp = NULL;
    int status = 0;
    esp_err_t err = https_perform(&req, &resp, &status);
    free(body);

    if (err != ESP_OK)
        return err;

    if (status != 200)
    {
        ESP_LOGE(TAG, "token endpoint returned %d: %.200s", status, resp);
        free(resp);
        return ESP_FAIL;
    }

    cJSON *json = cJSON_Parse(resp);
    free(resp);
    if (!json)
        return ESP_FAIL;

    cJSON *tok = cJSON_GetObjectItem(json, "access_token");
    cJSON *exp = cJSON_GetObjectItem(json, "expires_in");
    if (!cJSON_IsString(tok))
    {
        ESP_LOGE(TAG, "no access_token in response");
        cJSON_Delete(json);
        return ESP_FAIL;
    }

    free(s_token);
    s_token = strdup(tok->valuestring);

    time_t now;
    time(&now);
    int lifetime = cJSON_IsNumber(exp) ? exp->valueint : JWT_LIFETIME;
    s_token_expiry = now + lifetime;

    cJSON_Delete(json);

    if (!s_token)
    {
        s_token_expiry = 0;
        return ESP_ERR_NO_MEM;
    }

    ESP_LOGI(TAG, "Access token acquired (valid %ds)", lifetime);
    return ESP_OK;
}

/* ── public API ───────────────────────────────────────────────────────── */

esp_err_t google_auth_init (void)
{
    if (!s_mutex)
        s_mutex = xSemaphoreCreateMutex();
    if (!s_mutex)
        return ESP_ERR_NO_MEM;

    /* esp-tls does not initialise PSA for us; mbedtls 4 routes pk_sign through
       it, so do it here (idempotent) */
    psa_status_t ps = psa_crypto_init();
    if (ps != PSA_SUCCESS)
    {
        ESP_LOGE(TAG, "psa_crypto_init failed: %d", (int)ps);
        return ESP_FAIL;
    }

    ESP_LOGI(TAG, "Service account: %s", CONFIG_GOOGLE_SA_CLIENT_EMAIL);
    return ESP_OK;
}

esp_err_t google_auth_get_token (const char **out_token)
{
    if (!out_token)
        return ESP_ERR_INVALID_ARG;
    if (!s_mutex)
        return ESP_ERR_INVALID_STATE;

    xSemaphoreTake(s_mutex, portMAX_DELAY);

    time_t now;
    time(&now);

    esp_err_t err = ESP_OK;
    if (!s_token || now + RENEW_MARGIN >= s_token_expiry)
        err = fetch_token();

    if (err == ESP_OK)
        *out_token = s_token;

    xSemaphoreGive(s_mutex);
    return err;
}

void google_auth_invalidate (void)
{
    if (!s_mutex)
        return;
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    free(s_token);
    s_token = NULL;
    s_token_expiry = 0;
    xSemaphoreGive(s_mutex);
}
