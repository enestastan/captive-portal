#include "timed_jobs.h"
#include "telegram/telegram_bot.h"

#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "nvs.h"
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define TAG      "timed_jobs"
#define NVS_NS   "jobs"
#define MAX_JOBS TIMED_JOBS_MAX
#define CMD_LEN  TIMED_JOB_CMD_LEN

/* ── data model ───────────────────────────────────────────────────────── */

typedef struct
{
    uint8_t id;
    uint8_t hour;   /* 0-23                                 */
    uint8_t minute; /* 0-59                                 */
    uint8_t days;   /* bitmask  bit0=Mon … bit6=Sun         */
    char command[CMD_LEN];
} timed_job_t;

static timed_job_t s_jobs[MAX_JOBS];
static int s_job_count = 0;
static uint8_t s_next_id = 1;
static int s_last_minute = -1; /* prevents double-fire within same minute */
static SemaphoreHandle_t s_mutex;

static const char *DAY_NAMES[] = {"Mon", "Tue", "Wed", "Thu", "Fri", "Sat", "Sun"};

/* ── NVS persistence ──────────────────────────────────────────────────── */

static void save_jobs (void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK)
        return;

    nvs_set_u8(h, "count", (uint8_t)s_job_count);
    nvs_set_u8(h, "next_id", s_next_id);

    for (int i = 0; i < s_job_count; i++)
    {
        char key[16];
        snprintf(key, sizeof(key), "j%d", i);
        nvs_set_blob(h, key, &s_jobs[i], sizeof(timed_job_t));
    }
    /* erase stale slots */
    for (int i = s_job_count; i < MAX_JOBS; i++)
    {
        char key[16];
        snprintf(key, sizeof(key), "j%d", i);
        nvs_erase_key(h, key);
    }

    nvs_commit(h);
    nvs_close(h);
}

static void load_jobs (void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READONLY, &h) != ESP_OK)
        return;

    uint8_t count = 0;
    if (nvs_get_u8(h, "count", &count) != ESP_OK)
    {
        nvs_close(h);
        return;
    }
    nvs_get_u8(h, "next_id", &s_next_id);

    for (int i = 0; i < count && i < MAX_JOBS; i++)
    {
        char key[16];
        snprintf(key, sizeof(key), "j%d", i);
        size_t len = sizeof(timed_job_t);
        if (nvs_get_blob(h, key, &s_jobs[i], &len) == ESP_OK)
            s_job_count++;
    }

    nvs_close(h);
    ESP_LOGI(TAG, "Loaded %d job(s) from NVS", s_job_count);
}

/* ── day helpers ──────────────────────────────────────────────────────── */

static uint8_t parse_days (const char *str)
{
    if (!str || str[0] == '\0' || strcmp(str, "*") == 0)
        return 0x7F; /* every day */

    uint8_t mask = 0;
    char tmp[64];
    strlcpy(tmp, str, sizeof(tmp));

    char *tok = strtok(tmp, ",");
    while (tok)
    {
        /* single digit 0-6 */
        if (strlen(tok) == 1 && tok[0] >= '0' && tok[0] <= '6')
        {
            mask |= 1 << (tok[0] - '0');
        }
        else
        {
            for (int i = 0; i < 7; i++)
            {
                if (strncasecmp(tok, DAY_NAMES[i], 3) == 0)
                {
                    mask |= 1 << i;
                    break;
                }
            }
        }
        tok = strtok(NULL, ",");
    }
    return mask ? mask : 0x7F;
}

static void format_days (uint8_t days, char *out, size_t len)
{
    if (days == 0x7F)
    {
        strlcpy(out, "daily", len);
        return;
    }
    out[0] = '\0';
    for (int i = 0; i < 7; i++)
    {
        if (days & (1 << i))
        {
            if (out[0])
                strlcat(out, ",", len);
            strlcat(out, DAY_NAMES[i], len);
        }
    }
}

/* ── scheduler task ───────────────────────────────────────────────────── */

static void job_check_task (void *arg)
{
    while (1)
    {
        vTaskDelay(pdMS_TO_TICKS(30000)); /* check every 30 s */

        time_t now;
        time(&now);
        struct tm t;
        localtime_r(&now, &t);

        if (t.tm_year + 1900 < 2024)
            continue; /* SNTP not synced yet */

        int cur_min = t.tm_hour * 60 + t.tm_min;
        if (cur_min == s_last_minute)
            continue;
        s_last_minute = cur_min;

        /* tm_wday: 0=Sun 1=Mon … 6=Sat  →  our bitmask: bit0=Mon … bit6=Sun */
        int day_bit = (t.tm_wday == 0) ? 6 : t.tm_wday - 1;

        /* collect commands to run while holding the lock */
        char run[MAX_JOBS][CMD_LEN];
        int run_count = 0;

        xSemaphoreTake(s_mutex, portMAX_DELAY);
        for (int i = 0; i < s_job_count; i++)
        {
            if (s_jobs[i].hour == t.tm_hour && s_jobs[i].minute == t.tm_min &&
                (s_jobs[i].days & (1 << day_bit)))
            {
                ESP_LOGI(TAG, "Firing job #%d: %s", s_jobs[i].id, s_jobs[i].command);
                strlcpy(run[run_count++], s_jobs[i].command, CMD_LEN);
            }
        }
        xSemaphoreGive(s_mutex);

        /* dispatch outside the lock (may do HTTPS calls) */
        for (int i = 0; i < run_count; i++)
            telegram_bot_dispatch_cmd(run[i]);
    }
}

/* ── bot command handlers ─────────────────────────────────────────────── */

static void cmd_addjob (int64_t chat_id, const char *args)
{
    if (s_job_count >= MAX_JOBS)
    {
        telegram_bot_send_message(chat_id, "Job limit reached (max 16).");
        return;
    }

    int hour, minute;
    char rest[200] = {0};

    if (sscanf(args, "%d:%d %199[^\n]", &hour, &minute, rest) < 3 || rest[0] == '\0')
    {
        telegram_bot_send_message(chat_id,
                                  "Usage: /addjob HH:MM [days] /command [args]\n"
                                  "Examples:\n"
                                  "  /addjob 08:30 /status\n"
                                  "  /addjob 22:00 Mon,Fri /status\n"
                                  "  /addjob 12:00 * /reboot");
        return;
    }

    if (hour < 0 || hour > 23 || minute < 0 || minute > 59)
    {
        telegram_bot_send_message(chat_id, "Invalid time. Use HH:MM (00:00-23:59).");
        return;
    }

    /* parse optional days and the command */
    uint8_t days = 0x7F;
    const char *cmd = rest;

    if (rest[0] != '/')
    {
        char *slash = strchr(rest, '/');
        if (!slash)
        {
            telegram_bot_send_message(chat_id, "Command must start with /");
            return;
        }
        char days_str[64] = {0};
        int dlen = slash - rest;
        while (dlen > 0 && rest[dlen - 1] == ' ')
            dlen--;
        if (dlen > 0 && dlen < (int)sizeof(days_str))
        {
            memcpy(days_str, rest, dlen);
            days = parse_days(days_str);
        }
        cmd = slash;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    timed_job_t *job = &s_jobs[s_job_count];
    job->id = s_next_id++;
    job->hour = (uint8_t)hour;
    job->minute = (uint8_t)minute;
    job->days = days;
    strlcpy(job->command, cmd, CMD_LEN);
    s_job_count++;
    save_jobs();
    xSemaphoreGive(s_mutex);

    char dfmt[64];
    format_days(days, dfmt, sizeof(dfmt));

    char reply[384];
    snprintf(reply,
             sizeof(reply),
             "Job #%d added: %02d:%02d %s -> %s",
             job->id,
             hour,
             minute,
             dfmt,
             cmd);
    telegram_bot_send_message(chat_id, reply);
}

static void cmd_listjobs (int64_t chat_id, const char *args)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    if (s_job_count == 0)
    {
        xSemaphoreGive(s_mutex);
        telegram_bot_send_message(chat_id, "No scheduled jobs.");
        return;
    }

    char buf[1024];
    int off = snprintf(buf, sizeof(buf), "Scheduled jobs:\n\n");
    for (int i = 0; i < s_job_count && off < (int)sizeof(buf) - 80; i++)
    {
        char dfmt[64];
        format_days(s_jobs[i].days, dfmt, sizeof(dfmt));
        off += snprintf(buf + off,
                        sizeof(buf) - off,
                        "#%d  %02d:%02d  %s  %s\n",
                        s_jobs[i].id,
                        s_jobs[i].hour,
                        s_jobs[i].minute,
                        dfmt,
                        s_jobs[i].command);
    }
    xSemaphoreGive(s_mutex);

    telegram_bot_send_message(chat_id, buf);
}

static void cmd_deletejob (int64_t chat_id, const char *args)
{
    int id = atoi(args);
    if (id <= 0)
    {
        telegram_bot_send_message(chat_id, "Usage: /deletejob <id>");
        return;
    }

    xSemaphoreTake(s_mutex, portMAX_DELAY);
    for (int i = 0; i < s_job_count; i++)
    {
        if (s_jobs[i].id == id)
        {
            for (int j = i; j < s_job_count - 1; j++)
                s_jobs[j] = s_jobs[j + 1];
            s_job_count--;
            save_jobs();
            xSemaphoreGive(s_mutex);

            char reply[64];
            snprintf(reply, sizeof(reply), "Job #%d deleted.", id);
            telegram_bot_send_message(chat_id, reply);
            return;
        }
    }
    xSemaphoreGive(s_mutex);
    telegram_bot_send_message(chat_id, "Job not found.");
}

static void cmd_runjob (int64_t chat_id, const char *args)
{
    int id = atoi(args);
    if (id <= 0)
    {
        telegram_bot_send_message(chat_id, "Usage: /runjob <id>");
        return;
    }

    char cmd[CMD_LEN] = {0};
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    for (int i = 0; i < s_job_count; i++)
    {
        if (s_jobs[i].id == id)
        {
            strlcpy(cmd, s_jobs[i].command, CMD_LEN);
            break;
        }
    }
    xSemaphoreGive(s_mutex);

    if (cmd[0] == '\0')
    {
        telegram_bot_send_message(chat_id, "Job not found.");
        return;
    }

    char reply[160];
    snprintf(reply, sizeof(reply), "Running job #%d: %s", id, cmd);
    telegram_bot_send_message(chat_id, reply);
    telegram_bot_dispatch_cmd(cmd);
}

/* ── default jobs ─────────────────────────────────────────────────────── */

/* Seeding is remembered per group so that deleting a seeded job sticks across
   reboots — re-adding it on every boot would make /deletejob useless. */
static bool seed_group_done (const char *group)
{
    char key[16];
    snprintf(key, sizeof(key), "seed_%.9s", group);

    nvs_handle_t h;
    if (nvs_open(NVS_NS, NVS_READWRITE, &h) != ESP_OK)
        return true; /* fail closed: never seed if we cannot record having done so */

    uint8_t done = 0;
    bool already = (nvs_get_u8(h, key, &done) == ESP_OK && done);
    if (!already)
    {
        nvs_set_u8(h, key, 1);
        nvs_commit(h);
    }
    nvs_close(h);
    return already;
}

int timed_jobs_seed_once (const char *group, const timed_job_seed_t *seeds, int n)
{
    if (!group || !seeds || n <= 0)
        return 0;

    if (seed_group_done(group))
    {
        ESP_LOGI(TAG, "Seed group '%s' already applied", group);
        return 0;
    }

    int added = 0;
    xSemaphoreTake(s_mutex, portMAX_DELAY);

    for (int i = 0; i < n && s_job_count < MAX_JOBS; i++)
    {
        int hour, minute;
        if (sscanf(seeds[i].time_hhmm, "%d:%d", &hour, &minute) != 2 || hour < 0 || hour > 23 ||
            minute < 0 || minute > 59)
        {
            ESP_LOGW(TAG, "Bad seed time '%s' for %s", seeds[i].time_hhmm, seeds[i].command);
            continue;
        }

        timed_job_t *job = &s_jobs[s_job_count];
        job->id = s_next_id++;
        job->hour = (uint8_t)hour;
        job->minute = (uint8_t)minute;
        job->days = parse_days(seeds[i].days);
        strlcpy(job->command, seeds[i].command, CMD_LEN);
        s_job_count++;
        added++;

        ESP_LOGI(TAG, "Seeded job #%d: %02d:%02d %s", job->id, hour, minute, job->command);
    }

    if (added)
        save_jobs();
    xSemaphoreGive(s_mutex);

    return added;
}

/* ── public read API ──────────────────────────────────────────────────── */

int timed_jobs_snapshot (timed_job_snapshot_t *out, int max)
{
    xSemaphoreTake(s_mutex, portMAX_DELAY);
    int n = s_job_count < max ? s_job_count : max;
    for (int i = 0; i < n; i++)
    {
        out[i].id = s_jobs[i].id;
        out[i].hour = s_jobs[i].hour;
        out[i].minute = s_jobs[i].minute;
        out[i].days = s_jobs[i].days;
        strlcpy(out[i].command, s_jobs[i].command, TIMED_JOB_CMD_LEN);
    }
    xSemaphoreGive(s_mutex);
    return n;
}

/* ── init ─────────────────────────────────────────────────────────────── */

void timed_jobs_init (void)
{
    s_mutex = xSemaphoreCreateMutex();
    load_jobs();

    telegram_bot_register_command("/addjob", "Schedule: /addjob HH:MM [days] /cmd", cmd_addjob);
    telegram_bot_register_command("/listjobs", "List scheduled jobs", cmd_listjobs);
    telegram_bot_register_command("/deletejob", "Remove: /deletejob <id>", cmd_deletejob);
    telegram_bot_register_command("/runjob", "Run now: /runjob <id>", cmd_runjob);

    xTaskCreate(job_check_task, "job_chk", 10240, NULL, 4, NULL);
    ESP_LOGI(TAG, "Timed jobs ready (%d loaded)", s_job_count);
}
