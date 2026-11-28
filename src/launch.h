/* SPDX-License-Identifier: MIT */
#pragma once

#include <stdbool.h>
#include <stddef.h>

#include "log.h"

/* Game title ids only: NPXS ids are system apps. */
bool launch_valid_title_id(const char *title_id);

/*
 * Title id of the game that is running now, if any.
 * Returns true and fills title_id, or false when no game process exists.
 */
bool launch_running_title(char *title_id, size_t size);

/*
 * Stop the running game, as the home screen's "Close game" does.
 * Returns 0 once the close is taken, -1 with a message in error otherwise.
 */
int launch_close_title(log_t *log, char *error, size_t size);

/*
 * Start an installed title for the foreground user, as its home tile does.
 * Returns 0 once a launch is taken, -1 with a message in error otherwise.
 */
int launch_title(const char *title_id, log_t *log, char *error, size_t size);

#ifdef HOST_TEST
/* Aborts when the title id checks stop matching. */
void launch_self_check(void);
#endif
