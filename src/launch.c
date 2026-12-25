/* SPDX-License-Identifier: MIT */
/*
 * Starts an installed title. sceLncUtilLaunchApp first, then
 * sceSystemServiceLaunchApp, the order KrakenMount uses: SystemService often
 * refuses non-store titles.
 */
#include "launch.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#ifdef HOST_TEST
#include <stdlib.h>
#else
#include <pthread.h>

#include <ps5/kernel.h>
#endif

/*
 * Launch context built by SceShellCore (size 0x28). The field at 0x0c is 1
 * in the shell's own launches; leaving it 0 makes the crash reporter skip the
 * coredump (CRS canCoredump=false).
 */
typedef struct {
  uint32_t size;
  int32_t user_id;
  uint32_t app_opt;
  uint32_t flags;
  uint64_t crash_report;
  uint32_t check_flag;
  uint32_t padding;
  uint64_t reserved;
} launch_ctx_t;

bool launch_valid_title_id(const char *title_id) {
  size_t length = strlen(title_id);

  if (length != 9 || !memcmp(title_id, "NPXS", 4)) {
    return false;
  }
  for (size_t i = 0; i < 4; i++) {
    if (title_id[i] < 'A' || title_id[i] > 'Z') {
      return false;
    }
  }
  for (size_t i = 4; i < 9; i++) {
    if (title_id[i] < '0' || title_id[i] > '9') {
      return false;
    }
  }
  return true;
}

#ifdef HOST_TEST

int launch_title(const char *title_id, log_t *log, char *error, size_t size) {
  (void)title_id;
  (void)log;
  snprintf(error, size, "launch is not available on the host");
  return -1;
}

bool launch_running_title(char *title_id, size_t size) {
  (void)title_id;
  (void)size;
  return false;
}

int launch_close_title(log_t *log, char *error, size_t size) {
  (void)log;
  snprintf(error, size, "close is not available on the host");
  return -1;
}

void launch_self_check(void) {
  static const struct {
    const char *id;
    bool ok;
  } cases[] = {
      {"PPSA01234", true},  {"CUSA12345", true},  {"PPSA1234", false},  {"PPSA123456", false},
      {"ppsa01234", false}, {"PPSA0A234", false}, {"NPXS40000", false}, {NULL, false},
  };

  for (size_t i = 0; cases[i].id; i++) {
    if (launch_valid_title_id(cases[i].id) != cases[i].ok) {
      abort();
    }
  }
}

#else

int sceUserServiceInitialize(void *param);
int sceUserServiceGetForegroundUser(int *user_id);
int sceSystemServiceLaunchApp(const char *title_id, const char **argv, launch_ctx_t *ctx);
int sceSystemServiceGetAppIdOfRunningBigApp(void);
int sceSystemServiceGetAppTitleId(int app_id, char *title_id);

bool launch_running_title(char *title_id, size_t size) {
  char title[16] = "";
  int app_id = sceSystemServiceGetAppIdOfRunningBigApp();

  if (app_id <= 0) {
    return false;
  }
  if (sceSystemServiceGetAppTitleId(app_id, title) || !launch_valid_title_id(title)) {
    return false;
  }
  snprintf(title_id, size, "%s", title);
  return true;
}

typedef int (*lnc_launch_fn)(const char *title_id, const char **argv, launch_ctx_t *ctx);
typedef int (*lnc_kill_fn)(uint32_t app_id);

static lnc_launch_fn g_lnc_launch;
static lnc_kill_fn g_lnc_kill;
static pthread_once_t g_lnc_once = PTHREAD_ONCE_INIT;

/* A libSceSystemService export by NID; NULL when the module or symbol is absent. */
static void *system_service_fn(const char *nid) {
  uint32_t handle = 0;
  intptr_t address;

  if (kernel_dynlib_handle(-1, "libSceSystemService.sprx", &handle)) {
    return NULL;
  }
  address = kernel_dynlib_resolve(-1, handle, nid);
  return address ? (void *)address : NULL;
}

/* Resolved by NID so an unavailable symbol cannot stop the payload from
 * loading. f-Q8Nd33FBc = sceLncUtilInitialize, +nRJUD-7qCk =
 * sceLncUtilLaunchApp, SZ2uH5Abws8 = sceLncUtilKillApp. All of them are
 * resolved here because the SDK's kernel reads are not thread safe and
 * requests run on separate threads. */
static void lnc_init(void) {
  int (*init)(void) = (int (*)(void))system_service_fn("f-Q8Nd33FBc");

  (void)sceUserServiceInitialize(NULL);
  if (init) {
    (void)init();
  }
  g_lnc_launch = (lnc_launch_fn)system_service_fn("+nRJUD-7qCk");
  g_lnc_kill = (lnc_kill_fn)system_service_fn("SZ2uH5Abws8");
}

/* Submitted, or 0x80940005, which LncUtil returns for titles it starts anyway. */
static bool launch_taken(int result) { return result >= 0 || (uint32_t)result == 0x80940005; }

int launch_title(const char *title_id, log_t *log, char *error, size_t size) {
  launch_ctx_t ctx = {0};
  int user = -1;
  int result;

  if (!launch_valid_title_id(title_id)) {
    snprintf(error, size, "invalid title id");
    return -1;
  }
  pthread_once(&g_lnc_once, lnc_init);
  if (!sceUserServiceGetForegroundUser(&user) && user >= 0) {
    ctx.size = sizeof(ctx);
    ctx.user_id = user;
    ctx.flags = 1;
  } else {
    user = -1;
  }
  if (log) {
    log_printf(log, "launch %s: user 0x%x, context %s", title_id, (unsigned)user, user >= 0 ? "passed" : "omitted");
  }

  if (g_lnc_launch) {
    result = g_lnc_launch(title_id, NULL, user >= 0 ? &ctx : NULL);
    if (log) {
      log_printf(log, "launch %s: sceLncUtilLaunchApp: 0x%x", title_id, (unsigned)result);
    }
    if (launch_taken(result)) {
      return 0;
    }
  }
  result = sceSystemServiceLaunchApp(title_id, NULL, user >= 0 ? &ctx : NULL);
  if (log) {
    log_printf(log, "launch %s: sceSystemServiceLaunchApp: 0x%x", title_id, (unsigned)result);
  }
  if (result >= 0) {
    return 0;
  }
  snprintf(error, size, "launch failed (0x%x)", (unsigned)result);
  return -1;
}

int launch_close_title(log_t *log, char *error, size_t size) {
  int app_id = sceSystemServiceGetAppIdOfRunningBigApp();
  int result;

  if (app_id <= 0) {
    snprintf(error, size, "the game is not running");
    return -1;
  }
  pthread_once(&g_lnc_once, lnc_init);
  if (!g_lnc_kill) {
    snprintf(error, size, "sceLncUtilKillApp is not available");
    return -1;
  }
  result = g_lnc_kill((uint32_t)app_id);
  if (log) {
    log_printf(log, "close app 0x%x: sceLncUtilKillApp: 0x%x", (unsigned)app_id, (unsigned)result);
  }
  if (result) {
    snprintf(error, size, "close failed (0x%x)", (unsigned)result);
    return -1;
  }
  return 0;
}

#endif
