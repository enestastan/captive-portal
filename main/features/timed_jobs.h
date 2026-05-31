#pragma once

#include <stdint.h>

#define TIMED_JOBS_MAX    16
#define TIMED_JOB_CMD_LEN 128

typedef struct
{
    uint8_t id;
    uint8_t hour;
    uint8_t minute;
    uint8_t days;
    char command[TIMED_JOB_CMD_LEN];
} timed_job_snapshot_t;

/* Copy up to |max| jobs into |out|. Returns number copied.
   Safe to call from any task. */
int timed_jobs_snapshot (timed_job_snapshot_t *out, int max);

/* Register timed-job bot commands and start the scheduler task.
   Call after telegram_bot_init() and SNTP sync. */
void timed_jobs_init (void);
