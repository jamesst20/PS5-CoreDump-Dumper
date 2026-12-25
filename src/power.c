/* SPDX-License-Identifier: MIT */
/*
 * Detects rest mode.  The system state manager publishes its state in an
 * event flag, which changes before the console suspends.  SIGCONT and a nap
 * that lasted far too long cover the cases where that flag is unavailable or
 * the process was frozen before it could be read.
 */
#include "power.h"

#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <time.h>

#include "config.h"
#include "util.h"

#define STATE_FLAG "SceSystemStateMgrInfo"
#define STATE_SUSPENDING 300
#define STATE_STANDBY 500
#define STATE_WORKING 1000

#define WAIT_OR 2u
#define ERROR_EBUSY ((int)0x80020010u) /* no bit is set */

typedef intptr_t event_flag_t;

int sceKernelOpenEventFlag(event_flag_t *flag, const char *name);
int sceKernelPollEventFlag(event_flag_t flag, uint64_t pattern, unsigned int mode, uint64_t *result);
int sceKernelCloseEventFlag(event_flag_t flag);

static log_t *g_log;
static event_flag_t g_flag;
static bool g_flag_open;
static bool g_flag_failed;
static bool g_asleep;
static int64_t g_resumed_ms = -DUMPER_RESUME_GRACE_MS;
static volatile sig_atomic_t g_continued;

static void on_continue(int signal_number) {
  (void)signal_number;
  g_continued = 1;
}

static bool open_flag(void) {
  int result;

  if (g_flag_open) {
    return true;
  }
  result = sceKernelOpenEventFlag(&g_flag, STATE_FLAG);
  g_flag_open = result >= 0;
  if (!g_flag_open && !g_flag_failed) {
    log_printf(g_log, "power: cannot open %s: 0x%x", STATE_FLAG, (unsigned)result);
  }
  g_flag_failed = !g_flag_open;
  return g_flag_open;
}

/* The current system state, 0 when none is published, -1 when unknown. */
static int read_state(void) {
  uint64_t pattern = 0;
  int result;

  if (!open_flag()) {
    return -1;
  }
  result = sceKernelPollEventFlag(g_flag, UINT64_MAX, WAIT_OR, &pattern);
  if (result == ERROR_EBUSY) {
    return 0;
  }
  if (result < 0) {
    sceKernelCloseEventFlag(g_flag);
    g_flag_open = false;
    return -1;
  }
  return (int)(pattern & 0xffff);
}

static int64_t realtime_ms(void) {
  struct timespec ts;

  clock_gettime(CLOCK_REALTIME, &ts);
  return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

void power_init(log_t *log) {
  g_log = log;
  signal(SIGCONT, on_continue);
  (void)open_flag();
}

power_event_t power_wait(int milliseconds) {
  int64_t monotonic = time_monotonic_ms();
  int64_t realtime = realtime_ms();
  bool frozen;
  int state;

  sleep_ms(milliseconds);

  state = read_state();
  frozen = time_monotonic_ms() - monotonic >= milliseconds + DUMPER_FROZEN_MS;
  /* The wall clock can also jump when it is set, so only trust it when there
   * is no better source. */
  if (state < 0) {
    frozen = frozen || realtime_ms() - realtime >= milliseconds + DUMPER_FROZEN_MS;
  }
  if (g_continued) {
    g_continued = 0;
    frozen = true;
  }

  if (state == STATE_SUSPENDING || state == STATE_STANDBY) {
    if (g_asleep) {
      return POWER_NONE;
    }
    g_asleep = true;
    return POWER_SUSPEND;
  }

  /* Other states are passed through on the way to STATE_WORKING. */
  if (g_asleep ? state == STATE_WORKING || (state <= 0 && frozen)
               : frozen && time_monotonic_ms() - g_resumed_ms >= DUMPER_RESUME_GRACE_MS) {
    g_asleep = false;
    g_resumed_ms = time_monotonic_ms();
    return POWER_RESUME;
  }
  return POWER_NONE;
}
