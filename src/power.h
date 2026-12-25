/* SPDX-License-Identifier: MIT */
#pragma once

#include "log.h"

typedef enum {
  POWER_NONE,
  /* The console is entering rest mode: release devices and sockets now. */
  POWER_SUSPEND,
  /* The console is awake again.  Can arrive without a POWER_SUSPEND when the
   * process was frozen before it could see one. */
  POWER_RESUME,
} power_event_t;

void power_init(log_t *log);

/* Sleep for the given time, then report a rest mode change, if any. */
power_event_t power_wait(int milliseconds);
