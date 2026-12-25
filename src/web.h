/* SPDX-License-Identifier: MIT */
#pragma once

#include <stdbool.h>

#include "log.h"

/*
 * Serve the embedded web UI and the small JSON API on all interfaces.
 * Returns 0 when listening, -1 when the port could not be opened yet; the
 * server keeps retrying and replaces a socket that stops working.
 */
int web_start(unsigned short port, log_t *log);

/* Close the port during rest mode and open it again afterwards. */
void web_pause(bool paused);

/* Replace the listening socket, for example after the address changed. */
void web_reopen(void);

bool web_listening(void);
