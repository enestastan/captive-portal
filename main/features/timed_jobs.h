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

/* ── default jobs ─────────────────────────────────────────────────────── */

typedef struct
{
    const char *time_hhmm; /* "09:00"                            */
    const char *days;      /* "*" or "Mon,Fri" — as /addjob takes */
    const char *command;   /* "/budget"                           */
} timed_job_seed_t;

/* Install |seeds| the first time this |group| is seen, remembering the fact in
   NVS so the user's later edits and deletions are never resurrected on boot.
   Call after timed_jobs_init(). Returns the number of jobs actually added. */
int timed_jobs_seed_once (const char *group, const timed_job_seed_t *seeds, int n);
