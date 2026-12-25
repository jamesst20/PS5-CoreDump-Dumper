/* SPDX-License-Identifier: MIT */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <sys/file.h>
#include <sys/stat.h>

#include "config.h"
#include "dumper.h"
#include "fs.h"
#include "instance.h"
#include "klog.h"
#include "launch.h"
#include "log.h"
#include "notify.h"
#include "power.h"
#include "recorder.h"
#include "util.h"
#include "version.h"
#include "web.h"

static volatile sig_atomic_t g_stop;

static void on_signal(int signal_number) { g_stop = signal_number; }

static int acquire_instance_lock(void) {
  int fd;

  fd = open(DUMPER_LOCK_PATH, O_RDWR | O_CREAT | O_CLOEXEC, DUMPER_MODE_FILE);
  if (fd < 0) {
    return -1;
  }

  if (flock(fd, LOCK_EX | LOCK_NB)) {
    close(fd);
    return -2;
  }

  return fd;
}

#ifndef PATH_MAX
#define PATH_MAX 1024
#endif

static bool is_dump_name(const char *name) {
  const char *separator = strrchr(name, '_');

  if (!separator || (size_t)(separator - name) != 9 || !separator[1]) {
    return false;
  }
  for (const char *cursor = separator + 1; *cursor; cursor++) {
    if (*cursor < '0' || *cursor > '9') {
      return false;
    }
  }
  return true;
}

/* Dumps used to live directly under DUMPER_OUT_ROOT; keep them visible. */
static void migrate_old_dumps(void) {
  DIR *root = opendir(DUMPER_OUT_ROOT);
  struct dirent *entry;

  if (!root) {
    return;
  }
  while ((entry = readdir(root))) {
    char source[PATH_MAX];
    char dest[PATH_MAX];
    struct stat statbuf;

    if (!is_dump_name(entry->d_name)) {
      continue;
    }
    snprintf(source, sizeof(source), "%s/%s", DUMPER_OUT_ROOT, entry->d_name);
    if (stat(source, &statbuf) || !S_ISDIR(statbuf.st_mode)) {
      continue;
    }
    snprintf(dest, sizeof(dest), "%s/%s", DUMPER_DUMPS_ROOT, entry->d_name);
    (void)rename(source, dest);
  }
  closedir(root);
}

static void announce(log_t *log, const char *status, const char *ip) {
  char message[192];

  if (!web_listening()) {
    snprintf(message, sizeof(message), "CoreDump Dumper%s\nNow watching", status);
  } else if (*ip) {
    snprintf(message, sizeof(message), "CoreDump Dumper%s\nhttp://%s:%d", status, ip, DUMPER_WEB_PORT);
    log_printf(log, "web: http://%s:%d", ip, DUMPER_WEB_PORT);
  } else {
    snprintf(message, sizeof(message), "CoreDump Dumper%s\nport %d", status, DUMPER_WEB_PORT);
  }
  notify_send(message);
}

/* State of the main loop that depends on rest mode and the network. */
typedef struct {
  bool asleep;
  bool announce;
  char ip[64];
  int64_t resumed_ms;
  int64_t checked_ms;
} runtime_t;

/* Nothing may keep a device or a listening socket open across rest mode. */
static void release_resources(dumper_t *dumper, klog_t *klog) {
  web_pause(true);
  klog_pause(klog, true);
  dumper_release_watch(dumper);
}

static void handle_power(runtime_t *runtime, log_t *log, dumper_t *dumper, klog_t *klog, power_event_t event) {
  if (event == POWER_SUSPEND) {
    log_printf(log, "power: entering rest mode, releasing the kernel log and the web port");
    release_resources(dumper, klog);
    runtime->asleep = true;
  } else if (event == POWER_RESUME) {
    if (!runtime->asleep) {
      release_resources(dumper, klog);
    }
    log_printf(log, "power: resumed from rest mode, restarting services");
    klog_pause(klog, false);
    web_pause(false);
    runtime->asleep = false;
    runtime->announce = true;
    runtime->ip[0] = '\0';
    runtime->resumed_ms = time_monotonic_ms();
    runtime->checked_ms = runtime->resumed_ms;
  }
}

/* A listening socket can go quiet without an error when the network comes
 * back, so replace it whenever a new address shows up. */
static void check_network(runtime_t *runtime, log_t *log) {
  int64_t now_ms = time_monotonic_ms();
  char ip[64] = "";
  bool online;

  if (now_ms - runtime->checked_ms < DUMPER_NETWORK_CHECK_MS) {
    return;
  }
  runtime->checked_ms = now_ms;

  online = local_ipv4(ip, sizeof(ip));
  if (strcmp(ip, runtime->ip)) {
    log_printf(log, "network: address %s", online ? ip : "lost");
    strlcpy(runtime->ip, ip, sizeof(runtime->ip));
    if (online) {
      web_reopen();
      /* Announce on the next check, once the new socket is listening. */
      return;
    }
  }

  if (runtime->announce && ((online && web_listening()) || now_ms - runtime->resumed_ms >= DUMPER_NETWORK_WAIT_MS)) {
    runtime->announce = false;
    announce(log, ": service restored", runtime->ip);
  }
}

int main(void) {
  log_t log = {.fd = -1};
  dumper_t *dumper;
  klog_t *klog;
  int stopped;
  int lock_fd;
  bool root_pinned;
  runtime_t runtime = {0};

#ifdef HOST_TEST
  launch_self_check();
#endif

  /* Installed first, so that a stop request never interrupts fs_pin_root. */
  signal(SIGINT, on_signal);
  signal(SIGTERM, on_signal);
  signal(SIGHUP, on_signal);
  root_pinned = fs_pin_root();

  if (mkdir(DUMPER_OUT_ROOT, DUMPER_MODE_DIR) && errno != EEXIST) {
    fprintf(stderr, "coredump-dumper: mkdir %s: %s\n", DUMPER_OUT_ROOT, strerror(errno));
    return EXIT_FAILURE;
  }
  if (mkdir(DUMPER_DUMPS_ROOT, DUMPER_MODE_DIR) && errno != EEXIST) {
    fprintf(stderr, "coredump-dumper: mkdir %s: %s\n", DUMPER_DUMPS_ROOT, strerror(errno));
    return EXIT_FAILURE;
  }
  migrate_old_dumps();

  log_init(&log, DUMPER_LOG_PATH);
  log_printf(&log, "coredump-dumper %s started (pid %d)", DUMPER_VERSION, getpid());
  if (!root_pinned) {
    log_printf(&log, "cannot open the filesystem root, using the sandbox paths only");
  }

  /* Show up under a recognizable name in Payload Manager and stop an older
   * instance before taking the lock. */
  instance_claim_name();
  stopped = instance_take_over();
  if (stopped > 0) {
    log_printf(&log, "replaced %d previous instance(s)", stopped);
  } else if (stopped == -2) {
    /* Either a zombie, which no longer holds the lock, or really stuck. */
    log_printf(&log, "the previous instance is still listed after SIGKILL");
  } else if (stopped < 0) {
    log_printf(&log, "cannot inspect the process list for previous instances");
  }

  lock_fd = acquire_instance_lock();
  if (lock_fd == -2) {
    fprintf(stderr, "coredump-dumper: already running\n");
    log_printf(&log, "the previous instance still holds the lock, giving up");
    notify_send("CoreDump Dumper\nPrevious instance is stuck, restart the console");
    log_close(&log);
    return EXIT_SUCCESS;
  }
  if (lock_fd < 0) {
    fprintf(stderr, "coredump-dumper: cannot acquire lock: %s\n", strerror(errno));
    log_close(&log);
    return EXIT_FAILURE;
  }

  klog = klog_start(&log);
  if (!klog) {
    log_printf(&log, "continuing without kernel log capture");
  }

  if (!(dumper = dumper_create(&log, klog))) {
    log_printf(&log, "cannot initialize dumper");
    klog_stop(klog);
    log_close(&log);
    close(lock_fd);
    return EXIT_FAILURE;
  }

#ifndef HOST_TEST
  recorder_start(&log);
  (void)web_start(DUMPER_WEB_PORT, &log);
#endif

  /* Open the watch directory once before announcing, if possible. */
  dumper_poll(dumper);
  (void)local_ipv4(runtime.ip, sizeof(runtime.ip));
  announce(&log, "", runtime.ip);

  power_init(&log);
  runtime.checked_ms = time_monotonic_ms();

  while (!g_stop) {
    bool active = false;
    int delay_ms;

    /* A dump that is still being copied is finished even while suspending. */
    if (!runtime.asleep || dumper_busy(dumper)) {
      active = dumper_poll(dumper);
      if (runtime.asleep && !active) {
        dumper_release_watch(dumper);
      }
    }
    if (!runtime.asleep) {
      check_network(&runtime, &log);
    }

    delay_ms = active ? DUMPER_ACTIVE_MS : runtime.asleep ? DUMPER_ASLEEP_MS : DUMPER_IDLE_MS;
    handle_power(&runtime, &log, dumper, klog, power_wait(delay_ms));
  }

  log_printf(&log, "stopping (signal %d)", (int)g_stop);
  notify_send("CoreDump Dumper\nStopped");

  dumper_destroy(dumper);
  klog_stop(klog);
  log_close(&log);
  close(lock_fd);

  return EXIT_SUCCESS;
}
