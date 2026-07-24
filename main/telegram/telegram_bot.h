#pragma once

#include <stdbool.h>
#include <stdint.h>

/* ── command handler signature ────────────────────────────────────────── */
typedef void (*bot_cmd_handler_t)(int64_t chat_id, const char *args);

typedef struct
{
    const char *command;     /* e.g. "/status"                */
    const char *description; /* shown in /help                */
    bot_cmd_handler_t handler;
} bot_command_t;

/* ── callback query handler signature ────────────────────────────────── */

/* Called when a button is pressed.  |data| is the string after the
   registered prefix (e.g. prefix "menu:" + data "intercom"). */
typedef void (*bot_callback_handler_t)(int64_t chat_id,
                                       int64_t message_id,
                                       const char *callback_query_id,
                                       const char *data);

/* ── lifecycle ────────────────────────────────────────────────────────── */

/* Call once after WiFi is connected, before registering commands. */
void telegram_bot_init (void);

/* Register a slash-command.  Must be called before telegram_bot_start(). */
void telegram_bot_register_command (const char *command,
                                    const char *description,
                                    bot_cmd_handler_t handler);

/* Register a callback-query handler matched by prefix (e.g. "menu:").
   Must be called before telegram_bot_start(). */
void telegram_bot_register_callback (const char *prefix, bot_callback_handler_t handler);

/* Start the long-polling task (FreeRTOS task). */
void telegram_bot_start (void);

/* ── messaging ────────────────────────────────────────────────────────── */

/* Send a plain-text message to a specific chat. */
void telegram_bot_send_message (int64_t chat_id, const char *text);

/* Send to the default (configured) chat ID. */
void telegram_bot_send_default (const char *text);

/* Block until all queued/in-flight messages are sent, or |timeout_ms| elapses.
   Returns true if the outbox drained. Call before esp_restart(). */
bool telegram_bot_flush (int timeout_ms);

/* Queue a one-shot message sent automatically to the default chat once the
   polling task starts (e.g. a boot/reset status report).  This runs inside the
   poll task, which has enough stack for the TLS handshake — unlike app_main.
   The string is copied; call before telegram_bot_start(). */
void telegram_bot_set_startup_message (const char *text);

/* Send a message with an inline keyboard.
   |keyboard_json| must be a valid JSON string for the reply_markup field,
   e.g. "{\"inline_keyboard\":[[{\"text\":\"OK\",\"callback_data\":\"ok\"}]]}". */
void telegram_bot_send_message_kb (int64_t chat_id, const char *text, const char *keyboard_json);

/* Edit an existing message's text and keyboard in place.
   Pass NULL for keyboard_json to remove the keyboard. */
void telegram_bot_edit_message (int64_t chat_id,
                                int64_t message_id,
                                const char *text,
                                const char *keyboard_json);

/* Delete a message (e.g. to dismiss a menu). */
void telegram_bot_delete_message (int64_t chat_id, int64_t message_id);

/* Acknowledge a callback query (removes the loading spinner on the button). */
void telegram_bot_ack_answer (const char *callback_query_id);

/* Send a Force Reply prompt.  Telegram auto-focuses the reply bar for the
   user.  Returns the sent message_id (needed for set_pending_reply), or -1
   on error. */
int64_t telegram_bot_send_force_reply (int64_t chat_id, const char *prompt);

/* Register a pending Force Reply: the next message from |chat_id| that is a
   reply to |prompt_message_id| will be dispatched as "<command> <user_text>".
   Clears automatically after one use. */
void telegram_bot_set_pending_reply (int64_t chat_id,
                                     int64_t prompt_message_id,
                                     const char *command);

/* ── command dispatch ─────────────────────────────────────────────────── */

/* Execute a command string as if it arrived from Telegram.
   Safe to call from any FreeRTOS task with >=10 KB stack. */
void telegram_bot_dispatch_cmd (const char *command_line);

/* Read-only access to the command table (for /help). */
int telegram_bot_get_commands (const bot_command_t **out);

/* Configured default chat ID. */
int64_t telegram_bot_get_chat_id (void);
