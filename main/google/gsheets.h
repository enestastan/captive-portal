#pragma once

#include "cJSON.h"
#include "esp_err.h"
#include <stdbool.h>
#include <stddef.h>

/* Google Sheets API v4 client.
 *
 * A thin, feature-agnostic layer over spreadsheets.values — the C counterpart
 * of the SpreadsheetApp calls the Apps Script used.  Anything that needs the
 * spreadsheet (budget reporting, the gold-rate job, future features) goes
 * through here rather than talking to Google directly.
 *
 * Every call performs HTTPS and may mint an OAuth token, so all of these must
 * run on a task with a generous stack (>=16 KB) — see budget.c's worker.
 */

/* getValues equivalents: FORMATTED mirrors getDisplayValue() (locale-formatted
   strings such as "1.234,56"), UNFORMATTED yields raw JSON numbers — which is
   what you want for dates, since Sheets returns them as serial numbers rather
   than a locale-specific string. */
typedef enum
{
    GSHEETS_FORMATTED,
    GSHEETS_UNFORMATTED,
} gsheets_render_t;

/* One cell to write. |value| is a numeric literal when |numeric| is set (so
   Sheets stores a real number regardless of spreadsheet locale) and a plain
   string otherwise. */
typedef struct
{
    const char *range;
    const char *value;
    bool numeric;
} gsheets_cell_t;

/* Call once at startup (initialises the auth layer). */
esp_err_t gsheets_init (void);

/* ── reading ──────────────────────────────────────────────────────────── */

/* Fetch up to |n| A1 ranges in a single request.  On success |*out| holds the
   parsed batchGet response, which the caller must cJSON_Delete.  Pair with
   gsheets_values() to reach each range's cells. */
esp_err_t gsheets_batch_get (const char *const *ranges,
                             int n,
                             gsheets_render_t render,
                             cJSON **out);

/* The 2-D "values" array of the |index|-th range in a batchGet response, or
   NULL if that range came back empty. */
cJSON *gsheets_values (cJSON *response, int index);

/* Cell accessors over a gsheets_values() array.  Both return the fallback
   (NULL / 0.0) when the cell is missing or of the wrong type; |ok| is optional. */
const char *gsheets_cell_str (cJSON *values, int row, int col);
double gsheets_cell_num (cJSON *values, int row, int col, bool *ok);

/* Convenience: read a single cell as a display string. */
esp_err_t gsheets_get_cell (const char *range, gsheets_render_t render, char *out, size_t cap);

/* ── writing ──────────────────────────────────────────────────────────── */

/* Write |n| cells in one batchUpdate (valueInputOption=RAW). */
esp_err_t gsheets_batch_update (const gsheets_cell_t *cells, int n);

/* Convenience: write a single cell. */
esp_err_t gsheets_set_cell (const char *range, const char *value, bool numeric);

/* ── sheet helpers ────────────────────────────────────────────────────── */

/* Convert a Sheets serial date (days since 1899-12-30, as returned by an
   UNFORMATTED read) into a calendar date.  Any out param may be NULL. */
void gsheets_serial_to_ymd (double serial, int *year, int *month, int *day);

/* Render a 1-based column index as A1 letters ("N", "AA"). */
void gsheets_col_letters (int col, char *out, size_t cap);

/* Locate a column by its header text in row 1 of |sheet|, mirroring the Apps
   Script getColumnIndexByName (case-insensitive, trimmed).  |*out_col| is
   1-based.  Returns ESP_ERR_NOT_FOUND if no header matches. */
esp_err_t gsheets_column_by_name (const char *sheet, const char *name, int *out_col);
