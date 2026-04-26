#pragma once

#include <stdint.h>

/* ── command handler signature ────────────────────────────────────────── */
typedef void (*bot_cmd_handler_t)(int64_t chat_id, const char *args);

typedef struct
{
    const char *command;     /* e.g. "/status"                */
    const char *description; /* shown in /help                */
    bot_cmd_handler_t handler;
} bot_command_t;

/* ── lifecycle ────────────────────────────────────────────────────────── */

/* Call once after WiFi is connected, before registering commands. */
void telegram_bot_init (void);

/* Register a slash-command.  Must be called before telegram_bot_start(). */
void telegram_bot_register_command (const char *command,
                                    const char *description,
                                    bot_cmd_handler_t handler);

/* Start the long-polling task (FreeRTOS task). */
void telegram_bot_start (void);

/* ── messaging ────────────────────────────────────────────────────────── */

/* Send a plain-text message to a specific chat. */
void telegram_bot_send_message (int64_t chat_id, const char *text);

/* Send to the default (configured) chat ID. */
void telegram_bot_send_default (const char *text);

/* ── command dispatch ─────────────────────────────────────────────────── */

/* Execute a command string as if it arrived from Telegram.
   Safe to call from any FreeRTOS task with >=10 KB stack. */
void telegram_bot_dispatch (const char *command_line);

/* Read-only access to the command table (for /help). */
int telegram_bot_get_commands (const bot_command_t **out);

/* Configured default chat ID. */
int64_t telegram_bot_get_chat_id (void);
