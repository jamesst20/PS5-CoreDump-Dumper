/* SPDX-License-Identifier: MIT */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "log.h"

/*
 * Sample the ampr-emu-ng debug build's /metrics while a run is active.
 * Runs are started and stopped by hand; the thread only samples an active run.
 * Returns 0 when the thread started.
 */
int recorder_start(log_t *log);

/* Start a run now. Returns 0, -1 when port 9090 does not answer, -2 when a run is active. */
int recorder_begin(void);

/* Finish the active run. Returns 0, or -1 when no run is active. */
int recorder_end(void);

/* Add a marker to the active run. Returns 0, or -1 when no run is active. */
int recorder_marker(const char *text);

/* Delete marker `index` from a run. Returns 0, or -1 when it does not exist. */
int recorder_marker_delete(const char *run_name, unsigned index);

/* Concatenate a run's samples as a metrics.log body. */
int recorder_run_metrics(const char *run_name, char **out, size_t *length);

/* Name of the active run, or false when idle. */
bool recorder_active(char *name, size_t size);
