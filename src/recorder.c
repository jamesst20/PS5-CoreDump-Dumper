/* SPDX-License-Identifier: MIT */
/*
 * Records the ampr-emu-ng debug build's counters for a whole game run.
 * Each run is a directory under DUMPER_RUNS_ROOT with samples/<n>_<time>/
 * (metrics.txt and the debug pages captured with it), markers.json and
 * run.json. The server at 9090 lives inside the game, so the other pages are
 * fetched while it still answers; the last copies are kept.
 */
#include "recorder.h"

#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <sys/stat.h>
#include <sys/types.h>

#ifndef PATH_MAX
#define PATH_MAX 1024
#endif

#include "config.h"
#include "launch.h"
#include "util.h"
#include "web_debug.h"

#define RUN_NAME_MAX 64
#define RUN_BUILD_MAX 160

typedef struct {
  log_t *log;
  pthread_mutex_t mutex;
  bool active;
  char name[RUN_NAME_MAX];
  char path[PATH_MAX];
  char title[16];
  char build[RUN_BUILD_MAX];
  char sample_dir[PATH_MAX];
  time_t start;
  unsigned samples;
  unsigned since_extra;
  unsigned misses;
} recorder_t;

static recorder_t g_recorder = {.mutex = PTHREAD_MUTEX_INITIALIZER};

static void write_json_locked(time_t end) {
  char path[PATH_MAX];
  char *json;
  FILE *file;
  size_t size;

  json = malloc(512);
  if (!json) {
    return;
  }
  snprintf(path, sizeof(path), "%s/run.json", g_recorder.path);
  size = (size_t)snprintf(json, 512, "{\"title\":\"%s\",\"build\":\"%s\",\"start\":%lld,\"end\":%lld,\"samples\":%u}\n",
                          g_recorder.title, g_recorder.build, (long long)g_recorder.start, (long long)end, g_recorder.samples);
  if ((file = fopen(path, "w"))) {
    fwrite(json, 1, size, file);
    fclose(file);
  }
  free(json);
}

static void path_for(const char *name, char *path, size_t size) { snprintf(path, size, "%s/%s", DUMPER_RUNS_ROOT, name); }

static void start_run_locked(const char *sample) {
  char path[PATH_MAX];
  char *build;
  time_t now = time(NULL);
  FILE *file;

  if (!launch_running_title(g_recorder.title, sizeof(g_recorder.title))) {
    snprintf(g_recorder.title, sizeof(g_recorder.title), "GAME");
  }
  snprintf(g_recorder.name, sizeof(g_recorder.name), "%s_%lld", g_recorder.title, (long long)now);
  path_for(g_recorder.name, g_recorder.path, sizeof(g_recorder.path));
  if (mkdir(g_recorder.path, DUMPER_MODE_DIR) && errno != EEXIST) {
    if (g_recorder.log) {
      log_printf(g_recorder.log, "runs: cannot create %s: %s", g_recorder.path, strerror(errno));
    }
    return;
  }

  snprintf(path, sizeof(path), "%s/samples", g_recorder.path);
  if (mkdir(path, DUMPER_MODE_DIR) && errno != EEXIST) {
    return;
  }
  snprintf(path, sizeof(path), "%s/markers.json", g_recorder.path);
  if ((file = fopen(path, "w"))) {
    fputs("[]\n", file);
    fclose(file);
  }
  g_recorder.sample_dir[0] = '\0';

  g_recorder.active = true;
  g_recorder.start = now;
  g_recorder.samples = 0;
  g_recorder.since_extra = 0;
  g_recorder.build[0] = '\0';
  if ((build = strstr(sample, "build "))) {
    char *end = strchr(build, '\n');
    size_t length = end ? (size_t)(end - build - 6) : strlen(build + 6);
    if (length >= sizeof(g_recorder.build)) {
      length = sizeof(g_recorder.build) - 1;
    }
    memcpy(g_recorder.build, build + 6, length);
    g_recorder.build[length] = '\0';
  }
  write_json_locked(0);

  if (g_recorder.log) {
    log_printf(g_recorder.log, "runs: started %s", g_recorder.name);
  }
}

static void append_sample_locked(const char *sample) {
  char path[PATH_MAX];
  FILE *file;
  time_t now = time(NULL);

  snprintf(g_recorder.sample_dir, sizeof(g_recorder.sample_dir), "%s/samples/%06u_%lld", g_recorder.path, g_recorder.samples + 1,
           (long long)now);
  if (mkdir(g_recorder.sample_dir, DUMPER_MODE_DIR) && errno != EEXIST) {
    g_recorder.sample_dir[0] = '\0';
    return;
  }
  snprintf(path, sizeof(path), "%s/metrics.txt", g_recorder.sample_dir);
  if ((file = fopen(path, "w"))) {
    fwrite(sample, 1, strlen(sample), file);
    if (sample[0] && sample[strlen(sample) - 1] != '\n') {
      fputc('\n', file);
    }
    fclose(file);
  }
  g_recorder.samples++;
  write_json_locked(0);
}

static void finish_run_locked(void) {
  if (!g_recorder.active) {
    return;
  }
  write_json_locked(time(NULL));
  if (g_recorder.log) {
    log_printf(g_recorder.log, "runs: finished %s (%u samples)", g_recorder.name, g_recorder.samples);
  }
  g_recorder.active = false;
  g_recorder.name[0] = '\0';
  g_recorder.sample_dir[0] = '\0';
}

static void fetch_extra(const char *path) {
  static const char *const pages[] = {"fsfail", "queues", "threads", "modules"};
  char target[PATH_MAX];

  for (size_t i = 0; i < sizeof(pages) / sizeof(pages[0]); i++) {
    char *body = NULL;
    size_t length = 0;
    char endpoint[32];
    FILE *file;

    snprintf(endpoint, sizeof(endpoint), "/%s", pages[i]);
    if (!web_debug_get(endpoint, &body, &length)) {
      free(body);
      continue;
    }
    snprintf(target, sizeof(target), "%s/%s.txt", path, pages[i]);
    if ((file = fopen(target, "w"))) {
      fwrite(body, 1, length, file);
      fclose(file);
    }
    free(body);
  }
}

static void *recorder_thread(void *argument) {
  (void)argument;

  for (;;) {
    bool active;

    pthread_mutex_lock(&g_recorder.mutex);
    active = g_recorder.active;
    pthread_mutex_unlock(&g_recorder.mutex);

    if (active) {
      char fetch_path[PATH_MAX] = "";
      char *body = NULL;
      size_t length = 0;
      bool ok = web_debug_get("/metrics", &body, &length);
      bool extra = false;

      pthread_mutex_lock(&g_recorder.mutex);
      if (ok) {
        char current[16];
        if (launch_running_title(current, sizeof(current)) && strcmp(current, g_recorder.title)) {
          finish_run_locked();
        }
        if (g_recorder.active) {
          append_sample_locked(body);
          g_recorder.misses = 0;
          extra = g_recorder.since_extra++ == 0 || g_recorder.since_extra >= DUMPER_RUN_EXTRA_EVERY;
          if (extra) {
            g_recorder.since_extra = 1;
            snprintf(fetch_path, sizeof(fetch_path), "%s", g_recorder.sample_dir);
          }
        }
      } else if (++g_recorder.misses >= 3) {
        finish_run_locked();
      }
      pthread_mutex_unlock(&g_recorder.mutex);

      if (extra) {
        fetch_extra(fetch_path);
      }
      free(body);
    }
    sleep_ms(DUMPER_RUN_INTERVAL_MS);
  }
  return NULL;
}

int recorder_begin(void) {
  char *body = NULL;
  size_t length = 0;
  bool started = false;

  if (!web_debug_get("/metrics", &body, &length)) {
    free(body);
    return -1;
  }

  pthread_mutex_lock(&g_recorder.mutex);
  if (g_recorder.active) {
    pthread_mutex_unlock(&g_recorder.mutex);
    free(body);
    return -2;
  }
  start_run_locked(body);
  if (g_recorder.active) {
    append_sample_locked(body);
    g_recorder.misses = 0;
    started = true;
  }
  pthread_mutex_unlock(&g_recorder.mutex);
  free(body);
  return started ? 0 : -1;
}

int recorder_end(void) {
  int result = -1;

  pthread_mutex_lock(&g_recorder.mutex);
  if (g_recorder.active) {
    finish_run_locked();
    result = 0;
  }
  pthread_mutex_unlock(&g_recorder.mutex);
  return result;
}

int recorder_start(log_t *log) {
  pthread_t thread;

  g_recorder.log = log;
  mkdir(DUMPER_RUNS_ROOT, DUMPER_MODE_DIR);
  if (pthread_create(&thread, NULL, recorder_thread, NULL)) {
    if (log) {
      log_printf(log, "runs: cannot create the recorder thread");
    }
    return -1;
  }
  pthread_detach(thread);
  return 0;
}

typedef struct {
  long long t;
  char text[256];
} marker_t;

static void marker_unescape(const char *input, char *output, size_t size) {
  size_t used = 0;

  for (; *input && used + 1 < size; input++) {
    if (*input == '\\' && input[1]) {
      input++;
      switch (*input) {
      case 'n':
        output[used++] = '\n';
        break;
      case 'r':
        output[used++] = '\r';
        break;
      case 't':
        output[used++] = '\t';
        break;
      default:
        output[used++] = *input;
        break;
      }
    } else {
      output[used++] = *input;
    }
  }
  output[used] = '\0';
}

static int markers_load(const char *path, marker_t **out, size_t *count) {
  FILE *file;
  char *buffer;
  long size;
  marker_t *list = NULL;
  size_t used = 0;
  size_t cap = 0;

  *out = NULL;
  *count = 0;
  if (!(file = fopen(path, "rb"))) {
    return -1;
  }
  if (fseek(file, 0, SEEK_END) || (size = ftell(file)) < 0 || fseek(file, 0, SEEK_SET)) {
    fclose(file);
    return -1;
  }
  buffer = malloc((size_t)size + 1);
  if (!buffer) {
    fclose(file);
    return -1;
  }
  size = (long)fread(buffer, 1, (size_t)size, file);
  fclose(file);
  buffer[size] = '\0';

  if (buffer[0] != '[') {
    free(buffer);
    return -1;
  }

  char *cursor = buffer;
  while ((cursor = strstr(cursor, "\"t\":"))) {
    char *end;
    long long t;
    char *text;
    const char *close;
    char raw[512];
    size_t length;

    cursor += 4;
    t = strtoll(cursor, &end, 10);
    if (!(text = strstr(end, "\"text\":\""))) {
      break;
    }
    text += 8;
    close = text;
    while (*close && *close != '"') {
      close += *close == '\\' && close[1] ? 2 : 1;
    }
    length = (size_t)(close - text);
    if (length >= sizeof(raw)) {
      length = sizeof(raw) - 1;
    }
    memcpy(raw, text, length);
    raw[length] = '\0';
    if (used == cap) {
      cap = cap ? cap * 2 : 8;
      marker_t *grown = realloc(list, cap * sizeof(*list));
      if (!grown) {
        free(list);
        free(buffer);
        return -1;
      }
      list = grown;
    }
    list[used].t = t;
    marker_unescape(raw, list[used].text, sizeof(list[used].text));
    used++;
    cursor = *close == '"' ? (char *)close + 1 : (char *)close;
  }

  free(buffer);
  *out = list;
  *count = used;
  return 0;
}

static int markers_save(const char *path, const marker_t *list, size_t count) {
  FILE *file = fopen(path, "w");

  if (!file) {
    return -1;
  }
  fputc('[', file);
  for (size_t i = 0; i < count; i++) {
    char escaped[1024];
    size_t used = 0;

    for (const unsigned char *cursor = (const unsigned char *)list[i].text; *cursor && used + 7 < sizeof(escaped); cursor++) {
      if (*cursor == '"' || *cursor == '\\') {
        escaped[used++] = '\\';
        escaped[used++] = (char)*cursor;
      } else if (*cursor == '\n') {
        escaped[used++] = '\\';
        escaped[used++] = 'n';
      } else if (*cursor == '\r') {
        escaped[used++] = '\\';
        escaped[used++] = 'r';
      } else if (*cursor == '\t') {
        escaped[used++] = '\\';
        escaped[used++] = 't';
      } else if (*cursor < 0x20) {
        used += (size_t)snprintf(escaped + used, sizeof(escaped) - used, "\\u%04x", *cursor);
      } else {
        escaped[used++] = (char)*cursor;
      }
    }
    escaped[used] = '\0';
    fprintf(file, "%s{\"t\":%lld,\"text\":\"%s\"}", i ? "," : "", list[i].t, escaped);
  }
  fputs("]\n", file);
  fclose(file);
  return 0;
}

int recorder_marker(const char *text) {
  char path[PATH_MAX];
  marker_t *list = NULL;
  size_t count = 0;

  pthread_mutex_lock(&g_recorder.mutex);
  if (!g_recorder.active) {
    pthread_mutex_unlock(&g_recorder.mutex);
    return -1;
  }
  snprintf(path, sizeof(path), "%s/markers.json", g_recorder.path);
  markers_load(path, &list, &count);
  marker_t *grown = realloc(list, (count + 1) * sizeof(*list));
  if (!grown) {
    free(list);
    pthread_mutex_unlock(&g_recorder.mutex);
    return -1;
  }
  list = grown;
  list[count].t = (long long)time(NULL);
  strlcpy(list[count].text, text, sizeof(list[count].text));
  int result = markers_save(path, list, count + 1);
  free(list);
  pthread_mutex_unlock(&g_recorder.mutex);
  return result;
}

int recorder_marker_delete(const char *run_name, unsigned index) {
  char path[PATH_MAX];
  marker_t *list = NULL;
  size_t count = 0;

  pthread_mutex_lock(&g_recorder.mutex);
  snprintf(path, sizeof(path), "%s/%s/markers.json", DUMPER_RUNS_ROOT, run_name);
  markers_load(path, &list, &count);
  if (index >= count) {
    free(list);
    pthread_mutex_unlock(&g_recorder.mutex);
    return -1;
  }
  memmove(list + index, list + index + 1, (count - index - 1) * sizeof(*list));
  int result = markers_save(path, list, count - 1);
  free(list);
  pthread_mutex_unlock(&g_recorder.mutex);
  return result;
}

static int compare_names(const void *left, const void *right) {
  return strcmp(*(const char *const *)left, *(const char *const *)right);
}

static int read_text_file(const char *path, char **out, size_t *length) {
  FILE *file = fopen(path, "rb");
  long size;
  char *buffer;

  *out = NULL;
  *length = 0;
  if (!file) {
    return -1;
  }
  if (fseek(file, 0, SEEK_END) || (size = ftell(file)) < 0 || fseek(file, 0, SEEK_SET)) {
    fclose(file);
    return -1;
  }
  buffer = malloc((size_t)size + 1);
  if (!buffer) {
    fclose(file);
    return -1;
  }
  size = (long)fread(buffer, 1, (size_t)size, file);
  fclose(file);
  buffer[size] = '\0';
  *out = buffer;
  *length = (size_t)size;
  return 0;
}

static bool append_text(char **buffer, size_t *used, size_t *cap, const char *text, size_t length) {
  if (*used + length + 1 > *cap) {
    size_t next = *cap ? *cap * 2 : 8192;
    while (next < *used + length + 1) {
      next *= 2;
    }
    char *grown = realloc(*buffer, next);
    if (!grown) {
      return false;
    }
    *buffer = grown;
    *cap = next;
  }
  memcpy(*buffer + *used, text, length);
  *used += length;
  (*buffer)[*used] = '\0';
  return true;
}

int recorder_run_metrics(const char *run_name, char **out, size_t *length) {
  char root[PATH_MAX];
  char path[PATH_MAX];
  DIR *dir;
  struct dirent *entry;
  char **names = NULL;
  size_t count = 0;
  size_t cap = 0;
  char *buffer = NULL;
  size_t used = 0;
  size_t buffer_cap = 0;

  *out = NULL;
  *length = 0;
  snprintf(root, sizeof(root), "%s/%s/samples", DUMPER_RUNS_ROOT, run_name);
  if (!(dir = opendir(root))) {
    return -1;
  }
  while ((entry = readdir(dir))) {
    if (entry->d_name[0] == '.') {
      continue;
    }
    if (count == cap) {
      cap = cap ? cap * 2 : 32;
      char **grown = realloc(names, cap * sizeof(*names));
      if (!grown) {
        break;
      }
      names = grown;
    }
    names[count] = strdup(entry->d_name);
    if (names[count]) {
      count++;
    }
  }
  closedir(dir);
  if (count > 1) {
    qsort(names, count, sizeof(*names), compare_names);
  }

  for (size_t i = 0; i < count; i++) {
    char *text = NULL;
    size_t text_length = 0;
    char header[64];
    const char *separator = strrchr(names[i], '_');
    long long stamp = separator ? strtoll(separator + 1, NULL, 10) : 0;

    snprintf(path, sizeof(path), "%s/%s/metrics.txt", root, names[i]);
    if (!read_text_file(path, &text, &text_length)) {
      int header_length = snprintf(header, sizeof(header), "### %lld\n", stamp);
      append_text(&buffer, &used, &buffer_cap, header, (size_t)header_length);
      append_text(&buffer, &used, &buffer_cap, text, text_length);
      if (text_length && text[text_length - 1] != '\n') {
        append_text(&buffer, &used, &buffer_cap, "\n", 1);
      }
      free(text);
    }
    free(names[i]);
  }
  free(names);
  if (!buffer && !(buffer = strdup(""))) {
    return -1;
  }
  *out = buffer;
  *length = used;
  return 0;
}

bool recorder_active(char *name, size_t size) {
  bool active;

  pthread_mutex_lock(&g_recorder.mutex);
  active = g_recorder.active;
  if (active) {
    snprintf(name, size, "%s", g_recorder.name);
  }
  pthread_mutex_unlock(&g_recorder.mutex);
  return active;
}
