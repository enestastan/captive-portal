#pragma once

/* Budget tracking against the "Harcama Takip" spreadsheet — the firmware port
 * of the Apps Script bot.  Registers:
 *
 *   /budget [daily]  — monthly summary (limit, target, days left, remaining)
 *   /gettarget       — current "Kalan Hedefi"
 *   /settarget <n>   — overwrite "Kalan Hedefi"
 *   /updategold      — refresh gold/EUR rates on the "Yatırım" sheet
 *
 * and seeds the two daily timed jobs on first boot.  Call after
 * telegram_bot_init() and timed_jobs_init(), before telegram_bot_start().
 */
void budget_init (void);
