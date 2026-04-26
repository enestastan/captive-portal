#pragma once

/* Register timed-job bot commands and start the scheduler task.
   Call after telegram_bot_init() and SNTP sync. */
void timed_jobs_init (void);
