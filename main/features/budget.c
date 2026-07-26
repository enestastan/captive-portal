#include "budget.h"

#include "cJSON.h"
#include "esp_log.h"
#include "features/timed_jobs.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "google/gsheets.h"
#include "net/https_client.h"
#include "telegram/telegram_bot.h"
#include <ctype.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define TAG           "budget"
#define TROY_OUNCE_G  31.1034768
#define METALPRICE_URL                                                                             \
    "https://api.metalpriceapi.com/v1/latest?api_key=" CONFIG_METALPRICE_API_KEY                   \
    "&base=TRY&currencies=XAU,EUR"

/* Google's TLS handshake plus an RSA-2048 JWT signature needs far more stack
   than the poll task offers, so every spreadsheet operation is handed to this
   worker — the same pattern the Telegram outbox uses for its sends. */
#define WORKER_STACK  16384
#define QUEUE_DEPTH   4
#define ARG_CAP       32

typedef enum
{
    OP_SUMMARY,
    OP_GET_TARGET,
    OP_SET_TARGET,
    OP_UPDATE_GOLD,
} budget_op_t;

typedef struct
{
    budget_op_t op;
    int64_t chat_id;
    char arg[ARG_CAP];
} budget_req_t;

static QueueHandle_t s_queue = NULL;

/* Resolved lazily and cached: the header lookup never changes, and the month
   row only changes when the calendar month rolls over. */
static int s_col_remaining = 0;
static int s_col_target = 0;
static int s_row = 0;
static int s_row_year = 0;
static int s_row_month = 0;

/* ── sheet lookups ────────────────────────────────────────────────────── */

static esp_err_t resolve_columns (void)
{
    if (s_col_remaining && s_col_target)
        return ESP_OK;

    esp_err_t err = gsheets_column_by_name(CONFIG_BUDGET_SHEET,
                                           CONFIG_BUDGET_COL_REMAINING,
                                           &s_col_remaining);
    if (err != ESP_OK)
        return err;

    err = gsheets_column_by_name(CONFIG_BUDGET_SHEET, CONFIG_BUDGET_COL_TARGET, &s_col_target);
    if (err != ESP_OK)
        return err;

    ESP_LOGI(TAG, "Columns: remaining=%d target=%d", s_col_remaining, s_col_target);
    return ESP_OK;
}

/* The statement row for a month is the one dated the month *after* today —
   matching the Apps Script, which looked a month ahead because the sheet is
   keyed by credit-card statement date. */
static void target_month (int *year, int *month)
{
    time_t now;
    time(&now);
    struct tm t;
    localtime_r(&now, &t);

    int y = t.tm_year + 1900;
    int m = t.tm_mon + 2; /* tm_mon is 0-based, +1 for next month */
    if (m > 12)
    {
        m = 1;
        y++;
    }
    *year = y;
    *month = m;
}

static esp_err_t resolve_row (void)
{
    int want_y, want_m;
    target_month(&want_y, &want_m);

    if (s_row && s_row_year == want_y && s_row_month == want_m)
        return ESP_OK;

    char range[128];
    snprintf(range, sizeof(range), "%s!A2:A%d", CONFIG_BUDGET_SHEET, CONFIG_BUDGET_LAST_ROW);

    /* read unformatted so dates arrive as serial numbers rather than
       locale-formatted Turkish text ("1 Ağustos 2026") */
    const char *ranges[] = {range};
    cJSON *resp = NULL;
    esp_err_t err = gsheets_batch_get(ranges, 1, GSHEETS_UNFORMATTED, &resp);
    if (err != ESP_OK)
        return err;

    cJSON *values = gsheets_values(resp, 0);
    int n = values ? cJSON_GetArraySize(values) : 0;

    err = ESP_ERR_NOT_FOUND;
    for (int i = 0; i < n; i++)
    {
        bool ok = false;
        double serial = gsheets_cell_num(values, i, 0, &ok);
        if (!ok)
            continue;

        int y, m;
        gsheets_serial_to_ymd(serial, &y, &m, NULL);
        if (y == want_y && m == want_m)
        {
            s_row = i + 2; /* the scan starts at sheet row 2 */
            s_row_year = want_y;
            s_row_month = want_m;
            err = ESP_OK;
            break;
        }
    }

    cJSON_Delete(resp);

    if (err == ESP_OK)
        ESP_LOGI(TAG, "Month %04d-%02d -> row %d", want_y, want_m, s_row);
    else
        ESP_LOGE(TAG, "No row dated %04d-%02d in %s", want_y, want_m, CONFIG_BUDGET_SHEET);

    return err;
}

/* Build "<sheet>!<col><row>" for a resolved column index. */
static void cell_ref (int col, int row, char *out, size_t cap)
{
    char letters[8];
    gsheets_col_letters(col, letters, sizeof(letters));
    snprintf(out, cap, "%s!%s%d", CONFIG_BUDGET_SHEET, letters, row);
}

static esp_err_t prepare (void)
{
    esp_err_t err = resolve_columns();
    return err == ESP_OK ? resolve_row() : err;
}

/* ── operations ───────────────────────────────────────────────────────── */

static const char *fail_text (esp_err_t err)
{
    if (err == ESP_ERR_NOT_ALLOWED)
        return "Spreadsheet refused the write.\n"
               "Share it with the service account as an Editor:\n" CONFIG_GOOGLE_SA_CLIENT_EMAIL;
    if (err == ESP_ERR_NOT_FOUND)
        return "Could not locate the row/column for this month in the spreadsheet.";
    return "Spreadsheet request failed. Check the device log.";
}

static void do_summary (int64_t chat_id)
{
    esp_err_t err = prepare();
    if (err != ESP_OK)
    {
        telegram_bot_send_message(chat_id, fail_text(err));
        return;
    }

    char remaining_ref[128], target_ref[128], per_day_ref[128], days_ref[128];
    cell_ref(s_col_remaining, s_row, remaining_ref, sizeof(remaining_ref));
    cell_ref(s_col_target, s_row, target_ref, sizeof(target_ref));
    snprintf(per_day_ref, sizeof(per_day_ref), "%s!%s", CONFIG_BUDGET_SHEET,
             CONFIG_BUDGET_CELL_PER_DAY);
    snprintf(days_ref, sizeof(days_ref), "%s!%s", CONFIG_BUDGET_SHEET,
             CONFIG_BUDGET_CELL_DAYS_LEFT);

    /* one round-trip for all four display values */
    const char *ranges[] = {per_day_ref, target_ref, days_ref, remaining_ref};
    cJSON *resp = NULL;
    err = gsheets_batch_get(ranges, 4, GSHEETS_FORMATTED, &resp);
    if (err != ESP_OK)
    {
        telegram_bot_send_message(chat_id, fail_text(err));
        return;
    }

    const char *per_day = gsheets_cell_str(gsheets_values(resp, 0), 0, 0);
    const char *target = gsheets_cell_str(gsheets_values(resp, 1), 0, 0);
    const char *days_left = gsheets_cell_str(gsheets_values(resp, 2), 0, 0);
    const char *remaining = gsheets_cell_str(gsheets_values(resp, 3), 0, 0);

    char msg[320];
    snprintf(msg,
             sizeof(msg),
             "Limit: %s ₺/gün\n"
             "Hedef: %s ₺\n"
             "Kalan Gün: %s\n"
             "Kalan Para: %s ₺",
             per_day ? per_day : "-",
             target ? target : "-",
             days_left ? days_left : "-",
             remaining ? remaining : "-");

    cJSON_Delete(resp);
    telegram_bot_send_message(chat_id, msg);
}

static void do_get_target (int64_t chat_id)
{
    esp_err_t err = prepare();
    if (err != ESP_OK)
    {
        telegram_bot_send_message(chat_id, fail_text(err));
        return;
    }

    char ref[128], value[64];
    cell_ref(s_col_target, s_row, ref, sizeof(ref));

    err = gsheets_get_cell(ref, GSHEETS_FORMATTED, value, sizeof(value));
    if (err != ESP_OK)
    {
        telegram_bot_send_message(chat_id, fail_text(err));
        return;
    }

    char msg[128];
    snprintf(msg, sizeof(msg), "Target remaining: %s ₺", value);
    telegram_bot_send_message(chat_id, msg);
}

/* Normalise user input into a plain C double literal.  Accepts "12500" and
   "12500,75"; rejects thousands separators, which are ambiguous against the
   Turkish decimal comma ("12.500" could mean 12.5 or 12500). */
static bool normalise_amount (const char *in, char *out, size_t cap)
{
    char buf[ARG_CAP];
    size_t o = 0;
    for (const char *p = in; *p && o + 1 < sizeof(buf); p++)
        if (!isspace((unsigned char)*p))
            buf[o++] = *p;
    buf[o] = '\0';

    if (o == 0)
        return false;

    const char *p = buf;
    if (*p == '-' || *p == '+')
        p++;

    int digits = 0, seps = 0, digits_after_sep = 0;
    for (; *p; p++)
    {
        if (isdigit((unsigned char)*p))
        {
            digits++;
            if (seps)
                digits_after_sep++;
        }
        else if (*p == '.' || *p == ',')
        {
            if (++seps > 1)
                return false;
        }
        else
        {
            return false;
        }
    }

    if (digits == 0)
        return false;
    /* exactly three trailing digits after a separator reads as a thousands
       group far more often than as a fraction — refuse rather than guess */
    if (seps == 1 && digits_after_sep == 3)
        return false;

    for (char *q = buf; *q; q++)
        if (*q == ',')
            *q = '.';

    strlcpy(out, buf, cap);
    return true;
}

static void do_set_target (int64_t chat_id, const char *arg)
{
    char amount[ARG_CAP];
    if (!normalise_amount(arg, amount, sizeof(amount)))
    {
        telegram_bot_send_message(chat_id,
                                  "Usage: /settarget <amount>\n"
                                  "Examples: /settarget 12500  or  /settarget 12500,75\n"
                                  "Do not use thousands separators.");
        return;
    }

    esp_err_t err = prepare();
    if (err != ESP_OK)
    {
        telegram_bot_send_message(chat_id, fail_text(err));
        return;
    }

    char ref[128];
    cell_ref(s_col_target, s_row, ref, sizeof(ref));

    err = gsheets_set_cell(ref, amount, true);
    if (err != ESP_OK)
    {
        telegram_bot_send_message(chat_id, fail_text(err));
        return;
    }

    /* read back so the reply shows the sheet's own formatting, as the Apps
       Script did */
    char value[64];
    char msg[128];
    if (gsheets_get_cell(ref, GSHEETS_FORMATTED, value, sizeof(value)) == ESP_OK)
        snprintf(msg, sizeof(msg), "Target remaining set to: %s ₺", value);
    else
        snprintf(msg, sizeof(msg), "Target remaining set to: %s ₺", amount);

    telegram_bot_send_message(chat_id, msg);
}

static void do_update_gold (int64_t chat_id)
{
    if (strlen(CONFIG_METALPRICE_API_KEY) == 0)
    {
        telegram_bot_send_message(chat_id, "No metalprice API key configured.");
        return;
    }

    /* a single request covers both rates; the Apps Script made two */
    https_req_t req = {
        .url = METALPRICE_URL,
        .method = HTTP_METHOD_GET,
        .timeout_ms = 15000,
        .max_resp = 4096,
    };

    char *body = NULL;
    int status = 0;
    if (https_perform(&req, &body, &status) != ESP_OK || status != 200)
    {
        ESP_LOGE(TAG, "metalpriceapi status %d", status);
        free(body);
        telegram_bot_send_message(chat_id, "Could not reach the metal price API.");
        return;
    }

    cJSON *json = cJSON_Parse(body);
    free(body);

    cJSON *rates = json ? cJSON_GetObjectItem(json, "rates") : NULL;
    cJSON *xau = rates ? cJSON_GetObjectItem(rates, "TRYXAU") : NULL;
    cJSON *eur = rates ? cJSON_GetObjectItem(rates, "TRYEUR") : NULL;

    if (!cJSON_IsNumber(xau) || !cJSON_IsNumber(eur))
    {
        ESP_LOGE(TAG, "unexpected metalpriceapi payload");
        cJSON_Delete(json);
        telegram_bot_send_message(chat_id, "Metal price API returned an unexpected response.");
        return;
    }

    /* TRYXAU is TRY per troy ounce; the sheet tracks grams, less the
       buy/sell spread the bank applies */
    double gram = xau->valuedouble / TROY_OUNCE_G - CONFIG_GOLD_MARGIN_TRY;
    double eur_try = eur->valuedouble;
    cJSON_Delete(json);

    char gold_ref[128], eur_ref[128], gold_val[32], eur_val[32];
    snprintf(gold_ref, sizeof(gold_ref), "%s!%s", CONFIG_INVEST_SHEET, CONFIG_INVEST_CELL_GOLD);
    snprintf(eur_ref, sizeof(eur_ref), "%s!%s", CONFIG_INVEST_SHEET, CONFIG_INVEST_CELL_EUR);
    snprintf(gold_val, sizeof(gold_val), "%.6f", gram);
    snprintf(eur_val, sizeof(eur_val), "%.6f", eur_try);

    const gsheets_cell_t cells[] = {
        {.range = gold_ref, .value = gold_val, .numeric = true},
        {.range = eur_ref, .value = eur_val, .numeric = true},
    };

    esp_err_t err = gsheets_batch_update(cells, 2);
    if (err != ESP_OK)
    {
        telegram_bot_send_message(chat_id, fail_text(err));
        return;
    }

    char msg[160];
    snprintf(msg,
             sizeof(msg),
             "Rates updated\n"
             "Altın: %.2f ₺/gr\n"
             "EUR: %.2f ₺",
             gram,
             eur_try);
    telegram_bot_send_message(chat_id, msg);
}

/* ── worker ───────────────────────────────────────────────────────────── */

static void worker_task (void *arg)
{
    (void)arg;
    budget_req_t req;

    while (1)
    {
        if (xQueueReceive(s_queue, &req, portMAX_DELAY) != pdTRUE)
            continue;

        switch (req.op)
        {
        case OP_SUMMARY:
            do_summary(req.chat_id);
            break;
        case OP_GET_TARGET:
            do_get_target(req.chat_id);
            break;
        case OP_SET_TARGET:
            do_set_target(req.chat_id, req.arg);
            break;
        case OP_UPDATE_GOLD:
            do_update_gold(req.chat_id);
            break;
        }
    }
}

static void enqueue (budget_op_t op, int64_t chat_id, const char *arg)
{
    if (!s_queue)
        return;

    budget_req_t req = {.op = op, .chat_id = chat_id};
    if (arg)
        strlcpy(req.arg, arg, sizeof(req.arg));

    if (xQueueSend(s_queue, &req, 0) != pdTRUE)
    {
        ESP_LOGW(TAG, "worker queue full, dropping request");
        telegram_bot_send_message(chat_id, "Busy with another spreadsheet request — try again.");
    }
}

/* ── commands ─────────────────────────────────────────────────────────── */

static void cmd_budget (int64_t chat_id, const char *args)
{
    (void)args;
    enqueue(OP_SUMMARY, chat_id, NULL);
}

static void cmd_gettarget (int64_t chat_id, const char *args)
{
    (void)args;
    enqueue(OP_GET_TARGET, chat_id, NULL);
}

static void cmd_settarget (int64_t chat_id, const char *args)
{
    enqueue(OP_SET_TARGET, chat_id, args);
}

static void cmd_updategold (int64_t chat_id, const char *args)
{
    (void)args;
    enqueue(OP_UPDATE_GOLD, chat_id, NULL);
}

/* ── init ─────────────────────────────────────────────────────────────── */

void budget_init (void)
{
    if (gsheets_init() != ESP_OK)
    {
        ESP_LOGE(TAG, "Sheets client init failed — budget commands disabled");
        return;
    }

    s_queue = xQueueCreate(QUEUE_DEPTH, sizeof(budget_req_t));
    if (!s_queue)
    {
        ESP_LOGE(TAG, "Queue alloc failed — budget commands disabled");
        return;
    }
    xTaskCreate(worker_task, "budget", WORKER_STACK, NULL, 4, NULL);

    telegram_bot_register_command("/budget", "Monthly budget summary", cmd_budget);
    telegram_bot_register_command("/gettarget", "Show the remaining target", cmd_gettarget);
    telegram_bot_register_command("/settarget", "Set target: /settarget <amount>", cmd_settarget);
    telegram_bot_register_command("/updategold", "Refresh gold/EUR rates", cmd_updategold);

    /* seeded once, so a later /deletejob is not undone on the next boot */
    static const timed_job_seed_t seeds[] = {
        {.time_hhmm = CONFIG_GOLD_UPDATE_TIME, .days = "*", .command = "/updategold"},
        {.time_hhmm = CONFIG_BUDGET_SUMMARY_TIME, .days = "*", .command = "/budget"},
    };
    timed_jobs_seed_once("budget", seeds, sizeof(seeds) / sizeof(seeds[0]));

    ESP_LOGI(TAG, "Budget commands registered");
}
