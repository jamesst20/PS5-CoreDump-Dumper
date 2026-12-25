/* SPDX-License-Identifier: MIT */
/* Host-side smoke test support for the payload modules. */

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <sys/types.h>

intptr_t kernel_get_root_vnode(void) { return 1; }
intptr_t kernel_get_proc_rootdir(pid_t pid) {
  (void)pid;
  return 2;
}
int32_t kernel_set_proc_rootdir(pid_t pid, intptr_t vnode) {
  (void)pid;
  (void)vnode;
  return 0;
}

int klog_printf(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  vprintf(fmt, ap);
  va_end(ap);
  return 0;
}

int klog_puts(const char *string) {
  puts(string);
  return 0;
}

/* The system state is read from a file, so the test can fake rest mode. */
int sceKernelOpenEventFlag(intptr_t *flag, const char *name) {
  (void)name;
  *flag = 1;
  return 0;
}

int sceKernelPollEventFlag(intptr_t flag, uint64_t pattern, unsigned int mode, uint64_t *result) {
  FILE *file = fopen(TEST_STATE_PATH, "r");
  unsigned long long state = 0;

  (void)flag;
  (void)pattern;
  (void)mode;
  if (file) {
    if (fscanf(file, "%llu", &state) != 1) {
      state = 0;
    }
    fclose(file);
  }
  *result = state;
  return state ? 0 : (int)0x80020010u;
}

int sceKernelCloseEventFlag(intptr_t flag) {
  (void)flag;
  return 0;
}

typedef struct {
  char unused[45];
  char message[3075];
} notify_request_t;

int sceKernelSendNotificationRequest(int user_id, notify_request_t *request, size_t size, int flags) {
  (void)user_id;
  (void)size;
  (void)flags;
  printf("[toast] %s\n", request->message);
  return 0;
}

/* The host test builds without the web server. */
void web_pause(bool paused) { (void)paused; }
void web_reopen(void) {}
bool web_listening(void) { return false; }
