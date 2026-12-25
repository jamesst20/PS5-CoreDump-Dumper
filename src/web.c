/* SPDX-License-Identifier: MIT */
/*
 * Minimal HTTP server for the web UI: list, download and delete coredumps and
 * read the dumper and kernel logs. Every connection runs in its own detached
 * thread so a slow download never stalls the dumper.
 */
#include "web.h"

#include <ctype.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>
#include <unistd.h>

#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/types.h>

#include "config.h"
#include "fs.h"
#include "launch.h"
#include "log.h"
#include "recorder.h"
#include "util.h"
#include "web_assets.h"
#include "web_debug.h"
#include "web_util.h"

#ifndef PATH_MAX
#define PATH_MAX 1024
#endif

#define REQUEST_MAX 8192
#define LOG_READ_MAX (4u * 1024u * 1024u)
#define COPY_MAX (64u * 1024u)
#define WEB_THREAD_STACK (512u * 1024u)
#define RUN_NAME_MAX 64
#define WEB_POLL_MS 250
#define WEB_RETRY_MS 1000
/* Connections cut off by rest mode never report an error by themselves. */
#define WEB_IO_TIMEOUT_S 30

/* Set by web_start; launch attempts are logged to dumper.log. */
static log_t *web_log;

/* The accept thread owns the listening socket; others only set requests. */
static unsigned short web_port;
static atomic_bool web_paused;
static atomic_bool web_rebind;
static atomic_bool web_is_listening;

typedef struct {
  char name[NAME_MAX + 1];
  off_t bytes;
  time_t mtime;
  int files;
  bool has_log;
  bool has_video;
} dump_entry_t;

typedef struct {
  char name[NAME_MAX + 1];
  off_t bytes;
  time_t mtime;
} tar_entry_t;

static void web_buf_need(web_buf_t *buf, size_t extra) {
  if (buf->failed || buf->len + extra + 1 <= buf->cap) {
    return;
  }
  size_t cap = buf->cap ? buf->cap : 512;
  while (cap < buf->len + extra + 1) {
    cap *= 2;
  }
  char *grown = realloc(buf->data, cap);
  if (!grown) {
    buf->failed = true;
    return;
  }
  buf->data = grown;
  buf->cap = cap;
}

void web_buf_add(web_buf_t *buf, const void *data, size_t length) {
  web_buf_need(buf, length);
  if (buf->failed) {
    return;
  }
  memcpy(buf->data + buf->len, data, length);
  buf->len += length;
  buf->data[buf->len] = '\0';
}

void web_buf_puts(web_buf_t *buf, const char *text) { web_buf_add(buf, text, strlen(text)); }

void web_buf_printf(web_buf_t *buf, const char *format, ...) {
  char line[512];
  va_list ap;

  if (buf->failed) {
    return;
  }
  va_start(ap, format);
  int length = vsnprintf(line, sizeof(line), format, ap);
  va_end(ap);
  if (length > 0) {
    web_buf_add(buf, line, (size_t)length < sizeof(line) ? (size_t)length : sizeof(line) - 1);
  }
}

void web_buf_json(web_buf_t *buf, const char *text) {
  web_buf_puts(buf, "\"");
  for (const unsigned char *p = (const unsigned char *)text; *p; p++) {
    if (*p == '"' || *p == '\\') {
      web_buf_printf(buf, "\\%c", *p);
    } else if (*p < 0x20) {
      web_buf_printf(buf, "\\u%04x", *p);
    } else {
      web_buf_add(buf, p, 1);
    }
  }
  web_buf_puts(buf, "\"");
}

static bool send_all(int fd, const void *data, size_t length) {
  const char *cursor = data;

  while (length) {
    ssize_t written = send(fd, cursor, length, 0);
    if (written < 0 && errno == EINTR) {
      continue;
    }
    if (written <= 0) {
      return false;
    }
    cursor += written;
    length -= (size_t)written;
  }
  return true;
}

void web_send_reply(int fd, int status, const char *reason, const char *type, const char *extra, const char *body,
                    size_t length) {
  web_buf_t head = {0};

  web_buf_printf(&head, "HTTP/1.1 %d %s\r\n", status, reason);
  web_buf_printf(&head, "Content-Type: %s\r\n", type ? type : "text/plain; charset=utf-8");
  web_buf_printf(&head, "Content-Length: %zu\r\n", length);
  web_buf_puts(&head, "Access-Control-Allow-Origin: *\r\n");
  web_buf_puts(&head, "Connection: close\r\n");
  web_buf_puts(&head, "Cache-Control: no-store\r\n");
  if (extra) {
    web_buf_puts(&head, extra);
  }
  web_buf_puts(&head, "\r\n");
  if (!head.failed) {
    send_all(fd, head.data, head.len);
  }
  if (body && length) {
    send_all(fd, body, length);
  }
  free(head.data);
}

void web_send_text(int fd, int status, const char *reason, const char *text) {
  web_send_reply(fd, status, reason, "text/plain; charset=utf-8", NULL, text, strlen(text));
}

void web_send_buffer(int fd, int status, const char *reason, const char *type, web_buf_t *body) {
  if (body->failed) {
    web_send_text(fd, 500, "Internal Server Error", "out of memory\n");
  } else {
    web_send_reply(fd, status, reason, type, NULL, body->data ? body->data : "", body->len);
  }
  free(body->data);
  body->data = NULL;
}

/* Only direct children of the dump root with harmless names are reachable. */
bool web_valid_name(const char *name) {
  size_t length = strlen(name);

  if (length == 0 || length > NAME_MAX) {
    return false;
  }
  for (size_t i = 0; i < length; i++) {
    unsigned char c = (unsigned char)name[i];
    if (!isalnum(c) && c != '.' && c != '_' && c != '-') {
      return false;
    }
  }
  return true;
}

static int decode_segment(const char *source, size_t length, char *dest, size_t cap) {
  size_t out = 0;

  for (size_t i = 0; i < length; i++) {
    char c = source[i];
    if (c == '%' && i + 2 < length && isxdigit((unsigned char)source[i + 1]) && isxdigit((unsigned char)source[i + 2])) {
      char hex[3] = {source[i + 1], source[i + 2], 0};
      c = (char)strtol(hex, NULL, 16);
      i += 2;
    }
    if (out + 1 >= cap) {
      return -1;
    }
    dest[out++] = c;
  }
  dest[out] = '\0';
  return 0;
}

static int split_path(const char *path, char segments[][NAME_MAX + 1], int max) {
  const char *cursor = path;
  int count = 0;

  while (*cursor == '/') {
    cursor++;
  }
  while (*cursor) {
    const char *slash = strchr(cursor, '/');
    size_t length = slash ? (size_t)(slash - cursor) : strlen(cursor);

    if (length) {
      if (count == max || length > NAME_MAX || decode_segment(cursor, length, segments[count], NAME_MAX + 1)) {
        return -1;
      }
      count++;
    }
    if (!slash) {
      break;
    }
    cursor = slash + 1;
  }
  return count;
}

bool web_query_value(const char *query, const char *key, char *value, size_t cap) {
  size_t key_length = strlen(key);
  const char *cursor = query;

  while (cursor && *cursor) {
    if (!strncmp(cursor, key, key_length) && cursor[key_length] == '=') {
      const char *start = cursor + key_length + 1;
      const char *end = strchr(start, '&');
      size_t length = end ? (size_t)(end - start) : strlen(start);
      size_t out = 0;

      for (size_t i = 0; i < length; i++) {
        char c = start[i];
        if (c == '+') {
          c = ' ';
        } else if (c == '%' && i + 2 < length && isxdigit((unsigned char)start[i + 1]) && isxdigit((unsigned char)start[i + 2])) {
          char hex[3] = {start[i + 1], start[i + 2], 0};
          c = (char)strtol(hex, NULL, 16);
          i += 2;
        }
        if (out + 1 >= cap) {
          return false;
        }
        value[out++] = c;
      }
      value[out] = '\0';
      return true;
    }
    cursor = strchr(cursor, '&');
    if (cursor) {
      cursor++;
    }
  }
  return false;
}

static int compare_dumps(const void *left, const void *right) {
  const dump_entry_t *a = left;
  const dump_entry_t *b = right;

  if (a->mtime != b->mtime) {
    return a->mtime < b->mtime ? 1 : -1;
  }
  return strcmp(a->name, b->name);
}

static void emit_items(web_buf_t *json, const char *name) {
  char path[PATH_MAX];
  DIR *dir;
  struct dirent *entry;
  bool first = true;

  snprintf(path, sizeof(path), "%s/%s", DUMPER_DUMPS_ROOT, name);
  if (!(dir = opendir(path))) {
    return;
  }
  while ((entry = readdir(dir))) {
    char full[PATH_MAX];
    struct stat statbuf;

    if (entry->d_name[0] == '.') {
      continue;
    }
    snprintf(full, sizeof(full), "%s/%s", path, entry->d_name);
    if (stat(full, &statbuf) || !S_ISREG(statbuf.st_mode)) {
      continue;
    }
    web_buf_puts(json, first ? "" : ",");
    first = false;
    web_buf_puts(json, "{\"name\":");
    web_buf_json(json, entry->d_name);
    web_buf_printf(json, ",\"bytes\":%lld}", (long long)statbuf.st_size);
  }
  closedir(dir);
}

static dump_entry_t *collect_dumps(size_t *count_out) {
  dump_entry_t *entries = NULL;
  size_t count = 0;
  size_t cap = 0;
  DIR *root = opendir(DUMPER_DUMPS_ROOT);
  struct dirent *entry;

  *count_out = 0;
  if (!root) {
    return NULL;
  }
  while ((entry = readdir(root))) {
    char path[PATH_MAX];
    struct stat statbuf;
    DIR *dir;
    struct dirent *file;

    if (entry->d_name[0] == '.' || !web_valid_name(entry->d_name)) {
      continue;
    }
    snprintf(path, sizeof(path), "%s/%s", DUMPER_DUMPS_ROOT, entry->d_name);
    if (stat(path, &statbuf) || !S_ISDIR(statbuf.st_mode)) {
      continue;
    }
    if (count == cap) {
      cap = cap ? cap * 2 : 16;
      dump_entry_t *grown = realloc(entries, cap * sizeof(*entries));
      if (!grown) {
        free(entries);
        closedir(root);
        return NULL;
      }
      entries = grown;
    }
    dump_entry_t *item = &entries[count];
    memset(item, 0, sizeof(*item));
    strlcpy(item->name, entry->d_name, sizeof(item->name));
    item->mtime = statbuf.st_mtime;
    if ((dir = opendir(path))) {
      while ((file = readdir(dir))) {
        char full[PATH_MAX];
        struct stat file_stat;

        if (file->d_name[0] == '.') {
          continue;
        }
        snprintf(full, sizeof(full), "%s/%s", path, file->d_name);
        if (stat(full, &file_stat) || !S_ISREG(file_stat.st_mode)) {
          continue;
        }
        item->bytes += file_stat.st_size;
        item->files++;
        if (!strcmp(file->d_name, "_klog.txt")) {
          item->has_log = true;
        }
        if (fs_looks_like_video(file->d_name)) {
          item->has_video = true;
        }
      }
      closedir(dir);
    }
    count++;
  }
  closedir(root);
  if (count > 1) {
    qsort(entries, count, sizeof(*entries), compare_dumps);
  }
  *count_out = count;
  return entries;
}

static void api_dumps(int fd) {
  size_t count;
  dump_entry_t *entries = collect_dumps(&count);
  web_buf_t json = {0};

  web_buf_puts(&json, "{\"dumps\":[");
  for (size_t i = 0; i < count; i++) {
    web_buf_puts(&json, i ? ",{\"name\":" : "{\"name\":");
    web_buf_json(&json, entries[i].name);
    web_buf_printf(&json, ",\"bytes\":%lld,\"files\":%d,\"mtime\":%lld,\"log\":%s,\"video\":%s,\"items\":[",
                   (long long)entries[i].bytes, entries[i].files, (long long)entries[i].mtime,
                   entries[i].has_log ? "true" : "false", entries[i].has_video ? "true" : "false");
    emit_items(&json, entries[i].name);
    web_buf_puts(&json, "]}");
  }
  web_buf_puts(&json, "]}");
  free(entries);
  web_send_buffer(fd, 200, "OK", "application/json", &json);
}

static void api_logs(int fd) {
  size_t count;
  dump_entry_t *entries = collect_dumps(&count);
  struct stat statbuf;
  web_buf_t json = {0};
  bool first = true;

  web_buf_puts(&json, "{\"logs\":[");
  if (!stat(DUMPER_LOG_PATH, &statbuf) && S_ISREG(statbuf.st_mode)) {
    web_buf_printf(&json, "{\"name\":\"dumper.log\",\"bytes\":%lld}", (long long)statbuf.st_size);
    first = false;
  }
  for (size_t i = 0; i < count; i++) {
    char full[PATH_MAX];

    snprintf(full, sizeof(full), "%s/%s/_klog.txt", DUMPER_DUMPS_ROOT, entries[i].name);
    if (!stat(full, &statbuf) && S_ISREG(statbuf.st_mode)) {
      web_buf_puts(&json, first ? "" : ",");
      first = false;
      web_buf_printf(&json, "{\"name\":\"%s/_klog.txt\",\"bytes\":%lld}", entries[i].name, (long long)statbuf.st_size);
    }
    snprintf(full, sizeof(full), "%s/%s/_manifest.txt", DUMPER_DUMPS_ROOT, entries[i].name);
    if (!stat(full, &statbuf) && S_ISREG(statbuf.st_mode)) {
      web_buf_puts(&json, first ? "" : ",");
      first = false;
      web_buf_printf(&json, "{\"name\":\"%s/_manifest.txt\",\"bytes\":%lld}", entries[i].name, (long long)statbuf.st_size);
    }
  }
  web_buf_puts(&json, "]}");
  free(entries);
  web_send_buffer(fd, 200, "OK", "application/json", &json);
}

static void api_log(int fd, const char *query) {
  char name[NAME_MAX * 2 + 2];
  char path[PATH_MAX];
  char *file;
  struct stat statbuf;
  web_buf_t body = {0};

  if (!web_query_value(query, "name", name, sizeof(name))) {
    web_send_text(fd, 400, "Bad Request", "missing name\n");
    return;
  }
  if (!strcmp(name, "dumper.log")) {
    snprintf(path, sizeof(path), "%s", DUMPER_LOG_PATH);
  } else {
    char *slash = strchr(name, '/');
    if (!slash) {
      web_send_text(fd, 400, "Bad Request", "invalid log name\n");
      return;
    }
    *slash = '\0';
    file = slash + 1;
    if (!web_valid_name(name) || (strcmp(file, "_klog.txt") && strcmp(file, "_manifest.txt"))) {
      web_send_text(fd, 400, "Bad Request", "invalid log name\n");
      return;
    }
    snprintf(path, sizeof(path), "%s/%s/%s", DUMPER_DUMPS_ROOT, name, file);
  }

  int log_fd = open(path, O_RDONLY | O_CLOEXEC);
  if (log_fd < 0 || fstat(log_fd, &statbuf) || !S_ISREG(statbuf.st_mode)) {
    if (log_fd >= 0) {
      close(log_fd);
    }
    web_send_text(fd, 404, "Not Found", "log not found\n");
    return;
  }

  off_t start = statbuf.st_size > (off_t)LOG_READ_MAX ? statbuf.st_size - (off_t)LOG_READ_MAX : 0;
  if (start > 0) {
    web_buf_puts(&body, "[... earlier output truncated ...]\n\n");
  }
  if (lseek(log_fd, start, SEEK_SET) >= 0) {
    char chunk[COPY_MAX];
    ssize_t got;
    while ((got = read(log_fd, chunk, sizeof(chunk))) > 0) {
      web_buf_add(&body, chunk, (size_t)got);
      if (body.failed) {
        break;
      }
    }
  }
  close(log_fd);
  web_send_buffer(fd, 200, "OK", "text/plain; charset=utf-8", &body);
}

static int remove_tree(const char *path) {
  struct stat statbuf;

  if (lstat(path, &statbuf)) {
    return errno == ENOENT ? 0 : -1;
  }
  if (!S_ISDIR(statbuf.st_mode)) {
    return unlink(path);
  }

  DIR *dir = opendir(path);
  struct dirent *entry;
  int result = 0;

  if (!dir) {
    return -1;
  }
  while ((entry = readdir(dir))) {
    char child[PATH_MAX];

    if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) {
      continue;
    }
    snprintf(child, sizeof(child), "%s/%s", path, entry->d_name);
    if (remove_tree(child)) {
      result = -1;
    }
  }
  closedir(dir);
  if (rmdir(path)) {
    result = -1;
  }
  return result;
}

static void api_delete(int fd, const char *root, const char *name) {
  char path[PATH_MAX];
  web_buf_t json = {0};

  if (!web_valid_name(name)) {
    web_send_text(fd, 400, "Bad Request", "invalid name\n");
    return;
  }
  snprintf(path, sizeof(path), "%s/%s", root, name);
  if (remove_tree(path)) {
    web_send_text(fd, 500, "Internal Server Error", "cannot delete\n");
    return;
  }
  web_buf_puts(&json, "{\"ok\":true}");
  web_send_buffer(fd, 200, "OK", "application/json", &json);
}

static void tar_octal(char *field, size_t width, unsigned long long value) {
  char text[32];

  snprintf(text, sizeof(text), "%0*llo", (int)(width - 1), value);
  memcpy(field, text, width - 1);
  field[width - 1] = '\0';
}

static void tar_header(unsigned char *header, const char *directory, const tar_entry_t *entry) {
  memset(header, 0, 512);
  strlcpy((char *)header, entry->name, 100);
  tar_octal((char *)header + 100, 8, 0644);
  tar_octal((char *)header + 108, 8, 0);
  tar_octal((char *)header + 116, 8, 0);
  tar_octal((char *)header + 124, 12, (unsigned long long)entry->bytes);
  tar_octal((char *)header + 136, 12, (unsigned long long)entry->mtime);
  memset(header + 148, ' ', 8);
  header[156] = '0';
  memcpy(header + 257, "ustar", 6);
  memcpy(header + 263, "00", 2);
  strlcpy((char *)header + 345, directory, 155);

  unsigned int checksum = 0;
  for (size_t i = 0; i < 512; i++) {
    checksum += header[i];
  }
  char text[8];
  snprintf(text, sizeof(text), "%06o", checksum);
  memcpy(header + 148, text, 7);
}

static bool collect_tar_dir(const char *root, const char *directory, const char *relative, tar_entry_t **list, size_t *count,
                            size_t *cap, bool skip_video) {
  char path[PATH_MAX];
  DIR *dir;
  struct dirent *entry;
  bool ok = true;

  snprintf(path, sizeof(path), "%s/%s", root, directory);
  if (!(dir = opendir(path))) {
    return false;
  }
  while ((entry = readdir(dir))) {
    char full[PATH_MAX];
    char name[NAME_MAX + 1];
    struct stat statbuf;

    if (entry->d_name[0] == '.') {
      continue;
    }
    if (relative[0]) {
      snprintf(name, sizeof(name), "%s/%s", relative, entry->d_name);
    } else {
      strlcpy(name, entry->d_name, sizeof(name));
    }
    snprintf(full, sizeof(full), "%s/%s", path, entry->d_name);
    if (stat(full, &statbuf)) {
      continue;
    }
    if (S_ISDIR(statbuf.st_mode)) {
      char sub[PATH_MAX];
      snprintf(sub, sizeof(sub), "%s/%s", directory, entry->d_name);
      if (!collect_tar_dir(root, sub, name, list, count, cap, skip_video)) {
        ok = false;
      }
      continue;
    }
    if (!S_ISREG(statbuf.st_mode) || (skip_video && fs_looks_like_video(entry->d_name))) {
      continue;
    }
    if (*count == *cap) {
      *cap = *cap ? *cap * 2 : 16;
      tar_entry_t *grown = realloc(*list, *cap * sizeof(**list));
      if (!grown) {
        ok = false;
        break;
      }
      *list = grown;
    }
    memset(&(*list)[*count], 0, sizeof(**list));
    strlcpy((*list)[*count].name, name, sizeof((*list)[*count].name));
    (*list)[*count].bytes = statbuf.st_size;
    (*list)[*count].mtime = statbuf.st_mtime;
    (*count)++;
  }
  closedir(dir);
  return ok;
}

static tar_entry_t *collect_tar(const char *root, const char *directory, size_t *count_out, bool skip_video) {
  tar_entry_t *files = NULL;
  size_t count = 0;
  size_t cap = 0;

  *count_out = 0;
  collect_tar_dir(root, directory, "", &files, &count, &cap, skip_video);
  *count_out = count;
  return files;
}

static bool stream_file(int fd, const char *path, off_t expected) {
  int file = open(path, O_RDONLY | O_CLOEXEC);
  off_t left = expected;
  bool ok = true;

  if (file < 0) {
    return false;
  }
  while (left > 0 && ok) {
    char chunk[COPY_MAX];
    size_t want = left < (off_t)sizeof(chunk) ? (size_t)left : sizeof(chunk);
    ssize_t got = read(file, chunk, want);
    if (got < 0 && errno == EINTR) {
      continue;
    }
    if (got <= 0) {
      ok = false;
      break;
    }
    ok = send_all(fd, chunk, (size_t)got);
    left -= got;
  }
  close(file);
  return ok;
}

static void download_dump(int fd, const char *root, const char *name, const char *query) {
  size_t count;
  tar_entry_t *files;
  unsigned long long total = 1024; /* two zero blocks terminate the archive */
  char extra[NAME_MAX + 64];
  char path[PATH_MAX];
  char flag[8];
  bool skip_video;
  struct stat statbuf;

  skip_video = web_query_value(query, "novideo", flag, sizeof(flag)) && strcmp(flag, "0");
  snprintf(path, sizeof(path), "%s/%s", root, name);
  if (!web_valid_name(name) || stat(path, &statbuf) || !S_ISDIR(statbuf.st_mode)) {
    web_send_text(fd, 404, "Not Found", "not found\n");
    return;
  }
  files = collect_tar(root, name, &count, skip_video);
  for (size_t i = 0; i < count; i++) {
    total += 512 + ((unsigned long long)files[i].bytes + 511) / 512 * 512;
  }
  snprintf(extra, sizeof(extra), "Content-Disposition: attachment; filename=\"%s%s.tar\"\r\n", name,
           skip_video ? "-no-video" : "");
  web_send_reply(fd, 200, "OK", "application/x-tar", extra, NULL, (size_t)total);

  bool ok = true;
  for (size_t i = 0; i < count && ok; i++) {
    unsigned char header[512];
    tar_header(header, name, &files[i]);
    snprintf(path, sizeof(path), "%s/%s/%s", root, name, files[i].name);
    ok = send_all(fd, header, sizeof(header)) && stream_file(fd, path, files[i].bytes);
    if (ok && files[i].bytes % 512) {
      unsigned char padding[512] = {0};
      ok = send_all(fd, padding, 512 - (size_t)(files[i].bytes % 512));
    }
  }
  if (ok) {
    unsigned char end[1024] = {0};
    send_all(fd, end, sizeof(end));
  }
  free(files);
}

static void download_file(int fd, const char *root, const char *name, const char *file) {
  char path[PATH_MAX];
  char extra[NAME_MAX + 64];
  struct stat statbuf;

  if (!web_valid_name(name) || !web_valid_name(file)) {
    web_send_text(fd, 400, "Bad Request", "invalid name\n");
    return;
  }
  snprintf(path, sizeof(path), "%s/%s/%s", root, name, file);
  int handle = open(path, O_RDONLY | O_CLOEXEC);
  if (handle < 0 || fstat(handle, &statbuf) || !S_ISREG(statbuf.st_mode)) {
    if (handle >= 0) {
      close(handle);
    }
    web_send_text(fd, 404, "Not Found", "file not found\n");
    return;
  }
  close(handle);
  snprintf(extra, sizeof(extra), "Content-Disposition: attachment; filename=\"%s\"\r\n", file);
  web_send_reply(fd, 200, "OK", "application/octet-stream", extra, NULL, (size_t)statbuf.st_size);
  stream_file(fd, path, statbuf.st_size);
}

static void serve_static(int fd, const char *path) {
  const web_asset_t *asset = NULL;

  for (int i = 0; i < WEB_ASSET_COUNT; i++) {
    if (!strcmp(web_assets[i].path, path)) {
      asset = &web_assets[i];
      break;
    }
  }
  if (!asset && (!strcmp(path, "/") || !strrchr(path, '.'))) {
    for (int i = 0; i < WEB_ASSET_COUNT; i++) {
      if (!strcmp(web_assets[i].path, "/index.html")) {
        asset = &web_assets[i];
        break;
      }
    }
  }
  if (!asset) {
    web_send_text(fd, 404, "Not Found", "not found\n");
    return;
  }
  web_send_reply(fd, 200, "OK", asset->type, NULL, asset->data, asset->length);
}

static void api_running(int fd) {
  char title_id[16] = "";
  web_buf_t json = {0};

  if (launch_running_title(title_id, sizeof(title_id))) {
    web_buf_puts(&json, "{\"title_id\":");
    web_buf_json(&json, title_id);
    web_buf_puts(&json, "}");
  } else {
    web_buf_puts(&json, "{\"title_id\":null}");
  }
  web_send_buffer(fd, 200, "OK", "application/json", &json);
}

typedef struct {
  char name[NAME_MAX + 1];
  char title[32];
  char build[160];
  long long start;
  long long end;
  unsigned samples;
  off_t bytes;
  int files;
} run_entry_t;

static void json_string_field(const char *json, const char *key, char *out, size_t size) {
  char needle[32];
  const char *found;
  const char *close;
  size_t length;

  out[0] = '\0';
  snprintf(needle, sizeof(needle), "\"%s\":\"", key);
  if (!(found = strstr(json, needle))) {
    return;
  }
  found += strlen(needle);
  close = strchr(found, '"');
  length = close ? (size_t)(close - found) : strlen(found);
  if (length >= size) {
    length = size - 1;
  }
  memcpy(out, found, length);
  out[length] = '\0';
}

static long long json_number_field(const char *json, const char *key) {
  char needle[32];
  const char *found;

  snprintf(needle, sizeof(needle), "\"%s\":", key);
  if (!(found = strstr(json, needle))) {
    return 0;
  }
  return strtoll(found + strlen(needle), NULL, 10);
}

static int compare_runs(const void *left, const void *right) {
  const run_entry_t *a = left;
  const run_entry_t *b = right;

  if (a->start != b->start) {
    return a->start < b->start ? 1 : -1;
  }
  return strcmp(a->name, b->name);
}

static void api_runs(int fd) {
  char active[RUN_NAME_MAX];
  bool running = recorder_active(active, sizeof(active));
  run_entry_t *entries = NULL;
  size_t count = 0;
  size_t cap = 0;
  DIR *root = opendir(DUMPER_RUNS_ROOT);
  struct dirent *entry;
  web_buf_t json = {0};

  if (root) {
    while ((entry = readdir(root))) {
      char path[PATH_MAX];
      char summary[1024] = "";
      struct stat statbuf;
      FILE *file;
      DIR *dir;
      struct dirent *item;

      if (entry->d_name[0] == '.' || !web_valid_name(entry->d_name)) {
        continue;
      }
      snprintf(path, sizeof(path), "%s/%s", DUMPER_RUNS_ROOT, entry->d_name);
      if (stat(path, &statbuf) || !S_ISDIR(statbuf.st_mode)) {
        continue;
      }
      if (count == cap) {
        cap = cap ? cap * 2 : 16;
        run_entry_t *grown = realloc(entries, cap * sizeof(*entries));
        if (!grown) {
          free(entries);
          entries = NULL;
          count = 0;
          break;
        }
        entries = grown;
      }
      run_entry_t *item_entry = &entries[count];
      memset(item_entry, 0, sizeof(*item_entry));
      strlcpy(item_entry->name, entry->d_name, sizeof(item_entry->name));
      snprintf(path, sizeof(path), "%s/%s/run.json", DUMPER_RUNS_ROOT, entry->d_name);
      if ((file = fopen(path, "r"))) {
        size_t got = fread(summary, 1, sizeof(summary) - 1, file);
        summary[got] = '\0';
        fclose(file);
      }
      json_string_field(summary, "title", item_entry->title, sizeof(item_entry->title));
      json_string_field(summary, "build", item_entry->build, sizeof(item_entry->build));
      item_entry->start = json_number_field(summary, "start");
      item_entry->end = json_number_field(summary, "end");
      item_entry->samples = (unsigned)json_number_field(summary, "samples");
      snprintf(path, sizeof(path), "%s/%s", DUMPER_RUNS_ROOT, entry->d_name);
      if ((dir = opendir(path))) {
        while ((item = readdir(dir))) {
          char full[PATH_MAX];
          struct stat file_stat;

          if (item->d_name[0] == '.') {
            continue;
          }
          snprintf(full, sizeof(full), "%s/%s", path, item->d_name);
          if (stat(full, &file_stat) || !S_ISREG(file_stat.st_mode)) {
            continue;
          }
          item_entry->bytes += file_stat.st_size;
          item_entry->files++;
        }
        closedir(dir);
      }
      count++;
    }
    closedir(root);
  }
  if (count > 1) {
    qsort(entries, count, sizeof(*entries), compare_runs);
  }

  web_buf_puts(&json, "{\"active\":");
  if (running) {
    web_buf_json(&json, active);
  } else {
    web_buf_puts(&json, "null");
  }
  web_buf_puts(&json, ",\"runs\":[");
  for (size_t i = 0; i < count; i++) {
    web_buf_puts(&json, i ? ",{\"name\":" : "{\"name\":");
    web_buf_json(&json, entries[i].name);
    web_buf_puts(&json, ",\"title\":");
    web_buf_json(&json, entries[i].title);
    web_buf_puts(&json, ",\"build\":");
    web_buf_json(&json, entries[i].build);
    web_buf_printf(&json, ",\"start\":%lld,\"end\":%lld,\"samples\":%u,\"bytes\":%lld,\"files\":%d}", entries[i].start,
                   entries[i].end, entries[i].samples, (long long)entries[i].bytes, entries[i].files);
  }
  web_buf_puts(&json, "]}");
  free(entries);
  web_send_buffer(fd, 200, "OK", "application/json", &json);
}

static void api_marker(int fd, const char *query) {
  char text[256];

  if (!web_query_value(query, "text", text, sizeof(text)) || !text[0]) {
    web_send_text(fd, 400, "Bad Request", "missing text\n");
    return;
  }
  if (recorder_marker(text)) {
    web_send_text(fd, 409, "Conflict", "no run is active\n");
    return;
  }
  web_send_reply(fd, 204, "No Content", NULL, NULL, NULL, 0);
}

static void api_run_start(int fd) {
  int result = recorder_begin();

  if (result == -2) {
    web_send_text(fd, 409, "Conflict", "a run is already active\n");
  } else if (result) {
    web_send_text(fd, 409, "Conflict", "the ampr debug build does not answer on port 9090\n");
  } else {
    web_send_reply(fd, 204, "No Content", NULL, NULL, NULL, 0);
  }
}

static void api_run_stop(int fd) {
  if (recorder_end()) {
    web_send_text(fd, 409, "Conflict", "no run is active\n");
    return;
  }
  web_send_reply(fd, 204, "No Content", NULL, NULL, NULL, 0);
}

static void api_marker_delete(int fd, const char *name, const char *query) {
  char value[16];
  unsigned long index;

  if (!web_valid_name(name)) {
    web_send_text(fd, 400, "Bad Request", "invalid name\n");
    return;
  }
  if (!web_query_value(query, "index", value, sizeof(value))) {
    web_send_text(fd, 400, "Bad Request", "missing index\n");
    return;
  }
  index = strtoul(value, NULL, 10);
  if (recorder_marker_delete(name, (unsigned)index)) {
    web_send_text(fd, 404, "Not Found", "marker not found\n");
    return;
  }
  web_send_reply(fd, 204, "No Content", NULL, NULL, NULL, 0);
}

static void api_run_metrics(int fd, const char *name) {
  char *text = NULL;
  size_t length = 0;

  if (!web_valid_name(name) || recorder_run_metrics(name, &text, &length)) {
    web_send_text(fd, 404, "Not Found", "run not found\n");
    return;
  }
  web_send_reply(fd, 200, "OK", "text/plain; charset=utf-8", NULL, text, length);
  free(text);
}

static void api_close(int fd, const char *title_id) {
  char error[128];
  char running[16];

  if (!launch_valid_title_id(title_id)) {
    web_send_text(fd, 404, "Not Found", "invalid title id\n");
    return;
  }
  if (!launch_running_title(running, sizeof(running)) || strcmp(running, title_id)) {
    web_send_text(fd, 409, "Conflict", "the game is not running\n");
    return;
  }
  if (launch_close_title(web_log, error, sizeof(error))) {
    web_send_text(fd, 502, "Bad Gateway", error);
    return;
  }
  web_send_reply(fd, 204, "No Content", NULL, NULL, NULL, 0);
}

static void api_launch(int fd, const char *title_id) {
  char error[128];
  char running[16];

  if (!launch_valid_title_id(title_id)) {
    web_send_text(fd, 404, "Not Found", "invalid title id\n");
    return;
  }
  if (launch_running_title(running, sizeof(running))) {
    web_send_text(fd, 409, "Conflict", "a game is already running\n");
    return;
  }
  if (launch_title(title_id, web_log, error, sizeof(error))) {
    web_send_text(fd, 502, "Bad Gateway", error);
    return;
  }
  web_send_reply(fd, 204, "No Content", NULL, NULL, NULL, 0);
}

static void handle_api(int fd, const char *method, const char *path, const char *query) {
  char segments[4][NAME_MAX + 1];
  bool get = !strcmp(method, "GET");
  bool post = !strcmp(method, "POST");
  bool remove = !strcmp(method, "DELETE");
  int count = split_path(path, segments, 4);

  if (get && !strcmp(path, "/api/version")) {
    web_buf_t json = {0};
    web_buf_puts(&json, "{\"version\":");
    web_buf_json(&json, DUMPER_VERSION);
    web_buf_puts(&json, "}");
    web_send_buffer(fd, 200, "OK", "application/json", &json);
    return;
  }
  if (count < 2) {
    web_send_text(fd, 404, "Not Found", "not found\n");
    return;
  }

  if (!strcmp(segments[1], "running") && get && count == 2) {
    api_running(fd);
    return;
  }
  if (!strcmp(segments[1], "launch") && post && count == 3) {
    api_launch(fd, segments[2]);
    return;
  }
  if (!strcmp(segments[1], "close") && post && count == 3) {
    api_close(fd, segments[2]);
    return;
  }
  if (!strcmp(segments[1], "log") && get && count == 2) {
    api_log(fd, query);
    return;
  }
  if (!strcmp(segments[1], "logs") && get && count == 2) {
    api_logs(fd);
    return;
  }
  if (!strcmp(segments[1], "dumps")) {
    if (get && count == 2) {
      api_dumps(fd);
      return;
    }
    if (count >= 3) {
      const char *name = segments[2];
      if (remove && count == 3) {
        api_delete(fd, DUMPER_DUMPS_ROOT, name);
        return;
      }
      if (get && count == 3) {
        download_dump(fd, DUMPER_DUMPS_ROOT, name, query);
        return;
      }
      if (get && count == 4) {
        download_file(fd, DUMPER_DUMPS_ROOT, name, segments[3]);
        return;
      }
    }
  }
  if (!strcmp(segments[1], "runs")) {
    if (get && count == 2) {
      api_runs(fd);
      return;
    }
    if (count >= 3) {
      if (post && count == 3) {
        if (!strcmp(segments[2], "marker")) {
          api_marker(fd, query);
          return;
        }
        if (!strcmp(segments[2], "start")) {
          api_run_start(fd);
          return;
        }
        if (!strcmp(segments[2], "stop")) {
          api_run_stop(fd);
          return;
        }
      }
      if (remove && count == 4 && !strcmp(segments[3], "markers")) {
        api_marker_delete(fd, segments[2], query);
        return;
      }
      if (get && count == 4 && !strcmp(segments[3], "metrics.log")) {
        api_run_metrics(fd, segments[2]);
        return;
      }
      const char *name = segments[2];
      if (remove && count == 3) {
        api_delete(fd, DUMPER_RUNS_ROOT, name);
        return;
      }
      if (get && count == 3) {
        download_dump(fd, DUMPER_RUNS_ROOT, name, query);
        return;
      }
      if (get && count == 4) {
        download_file(fd, DUMPER_RUNS_ROOT, name, segments[3]);
        return;
      }
    }
  }
  web_send_text(fd, 404, "Not Found", "not found\n");
}

static void handle_request(int fd, char *request, bool csrf) {
  char method[8];
  char target[2048];

  if (sscanf(request, "%7s %2047s", method, target) != 2) {
    web_send_text(fd, 400, "Bad Request", "bad request\n");
    return;
  }
  if (!strcmp(method, "OPTIONS")) {
    web_send_reply(fd, 204, "No Content", NULL,
                   "Access-Control-Allow-Methods: GET, POST, DELETE, OPTIONS\r\n"
                   "Access-Control-Allow-Headers: Content-Type\r\n",
                   NULL, 0);
    return;
  }
  if (strcmp(method, "GET") && strcmp(method, "POST") && strcmp(method, "DELETE")) {
    web_send_text(fd, 405, "Method Not Allowed", "method not allowed\n");
    return;
  }

  char *query = strchr(target, '?');
  if (query) {
    *query++ = '\0';
  } else {
    query = target + strlen(target);
  }
  if (!strncmp(target, "/api/debug", 10) && (!target[10] || target[10] == '/')) {
    web_debug_route(fd, method, target, query, csrf);
  } else if (!strncmp(target, "/api/", 5)) {
    if (!strcmp(method, "POST") && strncmp(target, "/api/launch/", 12) && strncmp(target, "/api/close/", 11) &&
        strncmp(target, "/api/runs/", 10)) {
      web_send_text(fd, 405, "Method Not Allowed", "method not allowed\n");
    } else {
      handle_api(fd, method, target, query);
    }
  } else if (strcmp(method, "GET")) {
    web_send_text(fd, 405, "Method Not Allowed", "method not allowed\n");
  } else {
    serve_static(fd, target);
  }
}

static bool header_flag(const char *request, const char *name) {
  const char *end = strstr(request, "\r\n\r\n");
  const char *line = request;
  size_t name_length = strlen(name);

  if (!end) {
    return false;
  }
  while (line < end) {
    const char *next = strstr(line, "\r\n");
    size_t length = next ? (size_t)(next - line) : (size_t)(end - line);

    if (length > name_length && !strncasecmp(line, name, name_length) && line[name_length] == ':') {
      const char *value = line + name_length + 1;
      while (value < end && (*value == ' ' || *value == '\t')) {
        value++;
      }
      return value < end && *value == '1';
    }
    if (!next) {
      break;
    }
    line = next + 2;
  }
  return false;
}

static void *connection_thread(void *argument) {
  int fd = (int)(intptr_t)argument;
  char request[REQUEST_MAX];
  size_t length = 0;

  while (length + 1 < sizeof(request)) {
    ssize_t got = recv(fd, request + length, sizeof(request) - 1 - length, 0);
    if (got < 0 && errno == EINTR) {
      continue;
    }
    if (got <= 0) {
      break;
    }
    length += (size_t)got;
    request[length] = '\0';
    if (strstr(request, "\r\n\r\n") || strstr(request, "\n\n")) {
      break;
    }
  }
  request[length] = '\0';

  if (length) {
    handle_request(fd, request, header_flag(request, "X-Dumper-Debug"));
  }
  close(fd);
  return NULL;
}

static bool thread_attributes(pthread_attr_t *attributes) {
  if (pthread_attr_init(attributes)) {
    return false;
  }
  if (pthread_attr_setstacksize(attributes, WEB_THREAD_STACK)) {
    pthread_attr_destroy(attributes);
    return false;
  }
  return true;
}

static int open_listener(void) {
  int server = socket(AF_INET, SOCK_STREAM, 0);
  struct sockaddr_in address;
  int one = 1;
  int flags;

  if (server < 0) {
    return -1;
  }
  setsockopt(server, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
#ifdef SO_NOSIGPIPE
  setsockopt(server, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif

  memset(&address, 0, sizeof(address));
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_ANY);
  address.sin_port = htons(web_port);

  /* Non-blocking, so a connection dropped between poll and accept cannot
   * leave the thread stuck in accept. */
  flags = fcntl(server, F_GETFL, 0);
  if (flags < 0 || fcntl(server, F_SETFL, flags | O_NONBLOCK) || bind(server, (struct sockaddr *)&address, sizeof(address)) ||
      listen(server, 16)) {
    int saved_errno = errno;

    close(server);
    errno = saved_errno;
    return -1;
  }
  return server;
}

static void serve_connection(int fd, const pthread_attr_t *attributes) {
  struct timeval timeout = {.tv_sec = WEB_IO_TIMEOUT_S};
  pthread_t thread;
  int flags = fcntl(fd, F_GETFL, 0);

  /* FreeBSD passes O_NONBLOCK on to accepted sockets. */
  if (flags >= 0) {
    fcntl(fd, F_SETFL, flags & ~O_NONBLOCK);
  }
#ifdef SO_NOSIGPIPE
  int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
  setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
  setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));

  if (pthread_create(&thread, attributes, connection_thread, (void *)(intptr_t)fd)) {
    close(fd);
  } else {
    pthread_detach(thread);
  }
}

/* Returns false when the listening socket is dead and has to be replaced. */
static bool accept_one(int server, const pthread_attr_t *attributes) {
  struct pollfd entry = {.fd = server, .events = POLLIN};
  int ready = poll(&entry, 1, WEB_POLL_MS);
  int fd;

  if (ready < 0) {
    return errno == EINTR;
  }
  if (ready == 0) {
    return true;
  }
  if (entry.revents & (POLLERR | POLLHUP | POLLNVAL)) {
    errno = ENOTCONN;
    return false;
  }

  fd = accept(server, NULL, NULL);
  if (fd >= 0) {
    serve_connection(fd, attributes);
    return true;
  }
  switch (errno) {
  case EINTR:
  case EAGAIN:
  case ECONNABORTED:
    return true;
  case EMFILE:
  case ENFILE:
  case ENOBUFS:
  case ENOMEM:
    sleep_ms(WEB_POLL_MS);
    return true;
  default:
    return false;
  }
}

static void *accept_thread(void *argument) {
  int server = (int)(intptr_t)argument;
  pthread_attr_t attributes;
  bool sized = thread_attributes(&attributes);
  bool failure_logged = server < 0;

  for (;;) {
    bool paused = web_paused;

    if (paused || atomic_exchange(&web_rebind, false)) {
      if (server >= 0) {
        close(server);
        server = -1;
      }
      web_is_listening = false;
    }
    if (paused) {
      sleep_ms(50);
      continue;
    }

    if (server < 0) {
      server = open_listener();
      if (server < 0) {
        if (!failure_logged) {
          log_printf(web_log, "web: cannot listen on port %u, retrying: %s", web_port, strerror(errno));
          failure_logged = true;
        }
        sleep_ms(WEB_RETRY_MS);
        continue;
      }
      failure_logged = false;
      web_is_listening = true;
      log_printf(web_log, "web: listening on port %u", web_port);
    }

    if (!accept_one(server, sized ? &attributes : NULL)) {
      log_printf(web_log, "web: listening socket failed, reopening: %s", strerror(errno));
      web_rebind = true;
      sleep_ms(WEB_POLL_MS);
    }
  }
  return NULL;
}

int web_start(unsigned short port, log_t *log) {
  pthread_t thread;
  pthread_attr_t attributes;
  bool sized;
  int server;

  web_log = log;
  web_port = port;
  /* The console's socket layer does not always honour SO_NOSIGPIPE. A write
   * to a dropped connection would otherwise terminate the whole payload. */
  signal(SIGPIPE, SIG_IGN);

  server = open_listener();
  if (server < 0) {
    log_printf(log, "web: cannot listen on port %u, retrying: %s", port, strerror(errno));
  } else {
    log_printf(log, "web: listening on port %u", port);
  }
  web_is_listening = server >= 0;

  sized = thread_attributes(&attributes);
  if (pthread_create(&thread, sized ? &attributes : NULL, accept_thread, (void *)(intptr_t)server)) {
    log_printf(log, "web: cannot create the server thread");
    web_is_listening = false;
    if (server >= 0) {
      close(server);
    }
    return -1;
  }
  pthread_detach(thread);
  return server < 0 ? -1 : 0;
}

void web_pause(bool paused) {
  web_paused = paused;
  for (int waited = 0; paused && web_is_listening && waited < DUMPER_RELEASE_WAIT_MS; waited += 10) {
    sleep_ms(10);
  }
}

void web_reopen(void) { web_rebind = true; }

bool web_listening(void) { return web_is_listening; }
