/* SPDX-License-Identifier: MIT */
#pragma once

/*
 * Compile-time configuration.  Paths can be overridden from the command line
 * (the host smoke test does that to run in a temporary directory).
 */

#ifndef DUMPER_WATCH_DIR
#define DUMPER_WATCH_DIR "/devlog/system/sce_coredumps.0"
#endif

#ifndef DUMPER_OUT_ROOT
#define DUMPER_OUT_ROOT "/data/ps5-coredump-dumper"
#endif

#ifndef DUMPER_KLOG_PATH
#define DUMPER_KLOG_PATH "/dev/klog"
#endif

/* ampr-emu-ng run recordings: one directory per game run. */
#ifndef DUMPER_DUMPS_ROOT
#define DUMPER_DUMPS_ROOT DUMPER_OUT_ROOT "/coredumps"
#endif
#ifndef DUMPER_RUNS_ROOT
#define DUMPER_RUNS_ROOT DUMPER_OUT_ROOT "/runs"
#endif
#define DUMPER_RUN_INTERVAL_MS 2000
#define DUMPER_RUN_EXTRA_EVERY 15

/* The kernel keeps 19 characters.  The .elf suffix makes Payload Manager
 * list this as a user process. */
#define DUMPER_INSTANCE_NAME "coredump-dump.elf"

#define DUMPER_LOCK_PATH DUMPER_OUT_ROOT "/dumper.lock"
#define DUMPER_LOG_PATH DUMPER_OUT_ROOT "/dumper.log"

/* Web UI and JSON API, served by the payload on all interfaces.
 * Override at build time with -DDUMPER_WEB_PORT=<port>. */
#ifndef DUMPER_WEB_PORT
#define DUMPER_WEB_PORT 19090
#endif

/* The console normally deletes a coredump folder within seconds. */
#define DUMPER_IDLE_MS 100
#define DUMPER_ACTIVE_MS 25
#define DUMPER_STABLE_MS 900

/* Keep the kernel log from one minute before until three seconds after a
 * coredump folder disappears. */
#define DUMPER_KLOG_RETENTION_MS 60000
#define DUMPER_KLOG_GRACE_MS 3000
#define DUMPER_KLOG_MAX_BYTES (8u * 1024u * 1024u)

/* Rest mode.  A nap that takes this much longer than requested means the
 * whole process was frozen. */
#define DUMPER_ASLEEP_MS 250
#define DUMPER_FROZEN_MS 5000
#ifndef DUMPER_RESUME_GRACE_MS
#define DUMPER_RESUME_GRACE_MS 10000
#endif
#define DUMPER_RELEASE_WAIT_MS 1000
/* The network can take a while to come back after waking. */
#define DUMPER_NETWORK_CHECK_MS 2000
#define DUMPER_NETWORK_WAIT_MS 30000

/* How long a replaced instance gets to exit cleanly before SIGKILL, and
 * again before it is considered stuck. */
#define DUMPER_REPLACE_WAIT_MS 5000

#define DUMPER_COPY_CHUNK (8u * 1024u * 1024u)
#define DUMPER_READ_CHUNK (64u * 1024u)

#define DUMPER_MAX_ACTIVE 16u
#define DUMPER_MAX_FILES 256u
#define DUMPER_MAX_REMEMBERED 128u

/* devfs can briefly reject reads on a file another process is still
 * writing.  Retry with a fresh descriptor before giving up. */
#define DUMPER_READ_RETRIES 100
#define DUMPER_READ_RETRY_MS 10

#define DUMPER_MODE_FILE 0644
#define DUMPER_MODE_DIR 0755
