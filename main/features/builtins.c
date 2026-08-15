#include "builtins.h"
#include "features/timed_jobs.h"
#include "telegram/telegram_bot.h"
#include "wifi/wifi_manager.h"

#include "cJSON.h"
#include "esp_app_desc.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include <stdio.h>
#include <string.h>
#include <time.h>

#define TAG            "builtins"
#define NVS_NS_SYS     "system"
#define NVS_KEY_RSTCNT "rstcnt"

/* reset count + reason, captured once at boot (see builtins_init) */
static uint32_t s_reset_count = 0;
static esp_reset_reason_t s_reset_reason = ESP_RST_UNKNOWN;

/* ── static menu keyboards ────────────────────────────────────────────── */

static const char KB_TOP[] =
    "{\"inline_keyboard\":["
    "[{\"text\":\"Intercom\",\"callback_data\":\"menu:intercom\"}],"
    "[{\"text\":\"Budget\",\"callback_data\":\"menu:budget\"}],"
    "[{\"text\":\"Main Device\",\"callback_data\":\"menu:main\"}],"
    "[{\"text\":\"Scheduler\",\"callback_data\":\"menu:scheduler\"}],"
    "[{\"text\":\"List commands\",\"callback_data\":\"cmd:/listcommands\"}],"
    "[{\"text\":\"Close\",\"callback_data\":\"close:\"}]"
    "]}";

static const char KB_INTERCOM[] =
    "{\"inline_keyboard\":["
    "[{\"text\":\"Open door\",\"callback_data\":\"cmd:/opendoor\"}],"
    "[{\"text\":\"Auto-open door\",\"callback_data\":\"menu:autoopen\"}],"
    "[{\"text\":\"Show history\",\"callback_data\":\"cmd:/history\"}],"
    "[{\"text\":\"Set mode\",\"callback_data\":\"menu:mode\"}],"
    "[{\"text\":\"Reboot controller\",\"callback_data\":\"cmd:/resetintercom\"}],"
    "[{\"text\":\"Back\",\"callback_data\":\"menu:top\"}],"
    "[{\"text\":\"Close\",\"callback_data\":\"close:\"}]"
    "]}";

static const char KB_MODE[] = "{\"inline_keyboard\":["
                              "[{\"text\":\"Notify me only\",\"callback_data\":\"cmd:/mode me\"}],"
                              "[{\"text\":\"Notify all\",\"callback_data\":\"cmd:/mode all\"}],"
                              "[{\"text\":\"Back\",\"callback_data\":\"menu:intercom\"}]"
                              "]}";

static const char KB_BUDGET[] =
    "{\"inline_keyboard\":["
    "[{\"text\":\"Budget summary\",\"callback_data\":\"cmd:/budget\"}],"
    "[{\"text\":\"Get remaining target\",\"callback_data\":\"cmd:/gettarget\"}],"
    "[{\"text\":\"Set remaining target\",\"callback_data\":\"prompt:settarget\"}],"
    "[{\"text\":\"Update gold/EUR rates\",\"callback_data\":\"cmd:/updategold\"}],"
    "[{\"text\":\"Back\",\"callback_data\":\"menu:top\"}],"
    "[{\"text\":\"Close\",\"callback_data\":\"close:\"}]"
    "]}";

/* Presets rather than a free-text prompt: /autoopendoor takes minutes, and the
   handler treats 0 as "cancel". */
static const char KB_AUTOOPEN[] =
    "{\"inline_keyboard\":["
    "[{\"text\":\"30 minutes\",\"callback_data\":\"cmd:/autoopendoor 30\"}],"
    "[{\"text\":\"1 hour\",\"callback_data\":\"cmd:/autoopendoor 60\"}],"
    "[{\"text\":\"2 hours\",\"callback_data\":\"cmd:/autoopendoor 120\"}],"
    "[{\"text\":\"Turn off\",\"callback_data\":\"cmd:/autoopendoor 0\"}],"
    "[{\"text\":\"Back\",\"callback_data\":\"menu:intercom\"}]"
    "]}";

static const char KB_MAIN[] = "{\"inline_keyboard\":["
                              "[{\"text\":\"Device status\",\"callback_data\":\"cmd:/status\"}],"
                              "[{\"text\":\"Reboot device\",\"callback_data\":\"cmd:/reboot\"}],"
                              "[{\"text\":\"Reset WiFi\",\"callback_data\":\"cmd:/resetwifi\"}],"
                              "[{\"text\":\"Back\",\"callback_data\":\"menu:top\"}],"
                              "[{\"text\":\"Close\",\"callback_data\":\"close:\"}]"
                              "]}";

static const char KB_SCHEDULER[] =
    "{\"inline_keyboard\":["
    "[{\"text\":\"Add job\",\"callback_data\":\"prompt:addjob\"}],"
    "[{\"text\":\"List jobs\",\"callback_data\":\"cmd:/listjobs\"}],"
    "[{\"text\":\"Delete job\",\"callback_data\":\"menu:deletejob\"}],"
    "[{\"text\":\"Run job now\",\"callback_data\":\"menu:runjob\"}],"
    "[{\"text\":\"Back\",\"callback_data\":\"menu:top\"}],"
    "[{\"text\":\"Close\",\"callback_data\":\"close:\"}]"
    "]}";


/* ── dynamic job-list keyboard ────────────────────────────────────────── */

static void show_job_keyboard (int64_t chat_id,
                               int64_t message_id,
                               const char *cb_id,
                               bool is_delete)
{
    timed_job_snapshot_t jobs[TIMED_JOBS_MAX];
    int n = timed_jobs_snapshot(jobs, TIMED_JOBS_MAX);

    if (n == 0)
    {
        telegram_bot_edit_message(chat_id, message_id, "No scheduled jobs.", KB_SCHEDULER);
        telegram_bot_ack_answer(cb_id);
        return;
    }

    cJSON *rows = cJSON_CreateArray();
    for (int i = 0; i < n; i++)
    {
        char label[150], cb_data[48];
        snprintf(label,
                 sizeof(label),
                 "#%d  %02d:%02d  %s",
                 jobs[i].id,
                 jobs[i].hour,
                 jobs[i].minute,
                 jobs[i].command);
        snprintf(cb_data,
                 sizeof(cb_data),
                 "cmd:/%s %d",
                 is_delete ? "deletejob" : "runjob",
                 jobs[i].id);

        cJSON *btn = cJSON_CreateObject();
        cJSON_AddStringToObject(btn, "text", label);
        cJSON_AddStringToObject(btn, "callback_data", cb_data);
        cJSON *row = cJSON_CreateArray();
        cJSON_AddItemToArray(row, btn);
        cJSON_AddItemToArray(rows, row);
    }

    cJSON *back_btn = cJSON_CreateObject();
    cJSON_AddStringToObject(back_btn, "text", "Back");
    cJSON_AddStringToObject(back_btn, "callback_data", "menu:scheduler");
    cJSON *back_row = cJSON_CreateArray();
    cJSON_AddItemToArray(back_row, back_btn);
    cJSON_AddItemToArray(rows, back_row);

    cJSON *kb = cJSON_CreateObject();
    cJSON_AddItemToObject(kb, "inline_keyboard", rows);
    char *kb_json = cJSON_PrintUnformatted(kb);
    cJSON_Delete(kb);

    const char *title = is_delete ? "Select job to delete:" : "Select job to run now:";
    telegram_bot_edit_message(chat_id, message_id, title, kb_json);
    free(kb_json);
    telegram_bot_ack_answer(cb_id);
}

/* ── /help ────────────────────────────────────────────────────────────── */

static void cmd_help (int64_t chat_id, const char *args)
{
    telegram_bot_send_message_kb(chat_id, "Select a category:", KB_TOP);
}

/* ── /listcommands ────────────────────────────────────────────────────── */

static void cmd_listcommands (int64_t chat_id, const char *args)
{
    static const char list[] = "Available commands:\n"
                               "\n"
                               "Intercom\n"
                               "  /opendoor — Open door\n"
                               "  /autoopendoor [min] — Auto-answer rings "
                               "(default 60, 0 = off)\n"
                               "  /history — Show ring history\n"
                               "  /mode — Set notification mode\n"
                               "  /resetintercom — Reboot the controller\n"
                               "\n"
                               "Budget\n"
                               "  /budget — Monthly budget summary\n"
                               "  /gettarget — Show the remaining target\n"
                               "  /settarget <amount> — Set the remaining target\n"
                               "  /updategold — Refresh gold/EUR rates in the sheet\n"
                               "\n"
                               "Main Device\n"
                               "  /status — Device status\n"
                               "  /reboot — Reboot device\n"
                               "  /resetwifi — Reset WiFi credentials\n"
                               "\n"
                               "Scheduler\n"
                               "  /addjob — Schedule a command\n"
                               "  /listjobs — List scheduled jobs\n"
                               "  /deletejob — Remove a job\n"
                               "  /runjob — Run a job immediately";
    telegram_bot_send_message(chat_id, list);
}

/* ── inline keyboard callbacks ────────────────────────────────────────── */

static void on_menu_callback (int64_t chat_id,
                              int64_t message_id,
                              const char *cb_id,
                              const char *data)
{
    if (strcmp(data, "deletejob") == 0 || strcmp(data, "runjob") == 0)
    {
        show_job_keyboard(chat_id, message_id, cb_id, strcmp(data, "deletejob") == 0);
        return; /* answer_callback handled inside */
    }

    if (strcmp(data, "intercom") == 0)
        telegram_bot_edit_message(chat_id, message_id, "Intercom commands:", KB_INTERCOM);
    else if (strcmp(data, "budget") == 0)
        telegram_bot_edit_message(chat_id, message_id, "Budget:", KB_BUDGET);
    else if (strcmp(data, "mode") == 0)
        telegram_bot_edit_message(chat_id, message_id, "Who should be notified?", KB_MODE);
    else if (strcmp(data, "autoopen") == 0)
        telegram_bot_edit_message(chat_id,
                                  message_id,
                                  "Auto-answer rings for how long?",
                                  KB_AUTOOPEN);
    else if (strcmp(data, "main") == 0)
        telegram_bot_edit_message(chat_id, message_id, "Main device commands:", KB_MAIN);
    else if (strcmp(data, "scheduler") == 0)
        telegram_bot_edit_message(chat_id, message_id, "Scheduler:", KB_SCHEDULER);
    else /* "top" or unknown */
        telegram_bot_edit_message(chat_id, message_id, "Select a category:", KB_TOP);

    telegram_bot_ack_answer(cb_id);
}

static void on_cmd_callback (int64_t chat_id,
                             int64_t message_id,
                             const char *cb_id,
                             const char *data)
{
    (void)message_id;
    telegram_bot_ack_answer(cb_id);
    telegram_bot_dispatch_cmd(data);
}

static void on_prompt_callback (int64_t chat_id,
                                int64_t message_id,
                                const char *cb_id,
                                const char *data)
{
    (void)message_id;
    telegram_bot_ack_answer(cb_id);

    if (strcmp(data, "addjob") == 0)
    {
        int64_t prompt_id =
            telegram_bot_send_force_reply(chat_id,
                                          "Enter job details and I will schedule it.\n"
                                          "\n"
                                          "Format: HH:MM [days] /command\n"
                                          "\n"
                                          "Examples:\n"
                                          "  08:30 /status\n"
                                          "  22:00 Mon,Fri /status\n"
                                          "  12:00 * /reboot");
        if (prompt_id > 0)
            telegram_bot_set_pending_reply(chat_id, prompt_id, "/addjob");
    }
    else if (strcmp(data, "settarget") == 0)
    {
        int64_t prompt_id =
            telegram_bot_send_force_reply(chat_id,
                                          "Enter the new remaining target in ₺.\n"
                                          "\n"
                                          "Examples:\n"
                                          "  12500\n"
                                          "  12500,75\n"
                                          "\n"
                                          "Do not use thousands separators.");
        if (prompt_id > 0)
            telegram_bot_set_pending_reply(chat_id, prompt_id, "/settarget");
    }
}

static void on_close_callback (int64_t chat_id,
                               int64_t message_id,
                               const char *cb_id,
                               const char *data)
{
    (void)data;
    telegram_bot_ack_answer(cb_id);
    telegram_bot_delete_message(chat_id, message_id);
}

/* ── /status ──────────────────────────────────────────────────────────── */

/* mirrors ESP.getResetReason() on the NodeMCU side */
static const char *reset_reason_str (esp_reset_reason_t reason)
{
    switch (reason)
    {
    case ESP_RST_POWERON:
        return "Power on";
    case ESP_RST_EXT:
        return "External reset";
    case ESP_RST_SW:
        return "Software reset";
    case ESP_RST_PANIC:
        return "Exception/panic";
    case ESP_RST_INT_WDT:
        return "Interrupt watchdog";
    case ESP_RST_TASK_WDT:
        return "Task watchdog";
    case ESP_RST_WDT:
        return "Other watchdog";
    case ESP_RST_DEEPSLEEP:
        return "Deep sleep wake";
    case ESP_RST_BROWNOUT:
        return "Brownout";
    case ESP_RST_SDIO:
        return "SDIO reset";
    default:
        return "Unknown";
    }
}

/* Build the device status report.  Shared by the /status command and the
   boot-time status message so both show identical information. */
static void build_status (char *buf, size_t cap)
{
    int64_t up = esp_timer_get_time() / 1000000;

    /* All three numbers, not just the total: falling total is a leak, while a
       healthy total with a shrinking largest block is fragmentation. They look
       the same from the outside — every TLS handshake starts failing — so the
       distinction has to be visible without a serial console attached. */
    multi_heap_info_t hi;
    heap_caps_get_info(&hi, MALLOC_CAP_8BIT);

    char ssid[33] = "-";
    char ip[16] = "-";
    int rssi = 0;

    wifi_ap_record_t ap = {0};
    if (esp_wifi_sta_get_ap_info(&ap) == ESP_OK)
    {
        strlcpy(ssid, (char *)ap.ssid, sizeof(ssid));
        rssi = ap.rssi;
    }

    esp_netif_t *netif = esp_netif_get_handle_from_ifkey("WIFI_STA_DEF");
    if (netif)
    {
        esp_netif_ip_info_t info = {0};
        if (esp_netif_get_ip_info(netif, &info) == ESP_OK)
            snprintf(ip, sizeof(ip), IPSTR, IP2STR(&info.ip));
    }

    const esp_app_desc_t *desc = esp_app_get_description();

    time_t now;
    time(&now);
    struct tm t;
    localtime_r(&now, &t);
    char ts[32] = "not synced";
    if (t.tm_year + 1900 >= 2024)
        strftime(ts, sizeof(ts), "%Y-%m-%d %H:%M:%S", &t);

    snprintf(buf,
             cap,
             "Device Status\n"
             "Uptime: %lldh %lldm %llds\n"
             "Free heap: %lu (largest %lu, min %lu)\n"
             "WiFi: %s (%d dBm)\n"
             "IP: %s\n"
             "Time: %s\n"
             "Resets: %lu (%s)\n"
             "Firmware: %s",
             up / 3600,
             (up % 3600) / 60,
             up % 60,
             (unsigned long)hi.total_free_bytes,
             (unsigned long)hi.largest_free_block,
             (unsigned long)hi.minimum_free_bytes,
             ssid,
             rssi,
             ip,
             ts,
             (unsigned long)s_reset_count,
             reset_reason_str(s_reset_reason),
             desc->version);
}

static void cmd_status (int64_t chat_id, const char *args)
{
    char buf[512];
    build_status(buf, sizeof(buf));
    telegram_bot_send_message(chat_id, buf);
}

/* ── /reboot ──────────────────────────────────────────────────────────── */

static void cmd_reboot (int64_t chat_id, const char *args)
{
    telegram_bot_send_message(chat_id, "Rebooting...");
    telegram_bot_flush(3000); /* ensure the confirmation is sent before restart */
    esp_restart();
}

/* ── /resetwifi ───────────────────────────────────────────────────────── */

static void cmd_resetwifi (int64_t chat_id, const char *args)
{
    telegram_bot_send_message(chat_id, "Clearing WiFi credentials and rebooting...");
    telegram_bot_flush(3000); /* ensure the confirmation is sent before restart */
    wifi_manager_clear_credentials();
    esp_restart();
}

/* ── reset counter (persisted in NVS) ─────────────────────────────────── */

static uint32_t bump_reset_count (void)
{
    nvs_handle_t h;
    if (nvs_open(NVS_NS_SYS, NVS_READWRITE, &h) != ESP_OK)
    {
        ESP_LOGW(TAG, "NVS open failed — reset count unavailable");
        return 0;
    }

    uint32_t count = 0;
    nvs_get_u32(h, NVS_KEY_RSTCNT, &count); /* stays 0 if key absent */
    count++;
    nvs_set_u32(h, NVS_KEY_RSTCNT, count);
    nvs_commit(h);
    nvs_close(h);
    return count;
}

/* ── registration ─────────────────────────────────────────────────────── */

void builtins_init (void)
{
    /* capture reset reason + bump the persistent reset counter once at boot */
    s_reset_reason = esp_reset_reason();
    s_reset_count = bump_reset_count();
    ESP_LOGI(TAG,
             "Boot: reset #%lu (%s)",
             (unsigned long)s_reset_count,
             reset_reason_str(s_reset_reason));

    /* queue the same status text as a boot message; the bot's poll task sends
       it once started (app_main lacks the stack for the TLS handshake) */
    char status[512];
    build_status(status, sizeof(status));
    telegram_bot_set_startup_message(status);

    telegram_bot_register_command("/help", "Show command menu", cmd_help);
    telegram_bot_register_command("/listcommands",
                                  "List all commands by category",
                                  cmd_listcommands);
    telegram_bot_register_command("/status",
                                  "Device status (uptime, heap, WiFi, time)",
                                  cmd_status);
    telegram_bot_register_command("/reboot", "Reboot the device", cmd_reboot);
    telegram_bot_register_command("/resetwifi", "Clear WiFi credentials and reboot", cmd_resetwifi);

    telegram_bot_register_callback("menu:", on_menu_callback);
    telegram_bot_register_callback("cmd:", on_cmd_callback);
    telegram_bot_register_callback("prompt:", on_prompt_callback);
    telegram_bot_register_callback("close:", on_close_callback);

    ESP_LOGI(TAG, "Built-in commands registered");
}
