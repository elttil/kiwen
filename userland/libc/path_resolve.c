// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <limits.h>
#include <stdbool.h>
#include <mount_table.h>
#include <path_resolve.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/fsproto.h>

size_t path_make_absolute(const char *in, char *out, size_t out_size) {
  if (out_size < 2) {
    return 0;
  }

  const char *base = getenv("PWD");
  if (!base || '/' != base[0]) {
    base = "/";
  }

  char combined[PATH_MAX * 2];
  if ('/' == in[0]) {
    snprintf(combined, sizeof(combined), "%s", in);
  } else {
    snprintf(combined, sizeof(combined), "%s/%s", base, in);
  }

  char *segments[64];
  int depth = 0;
  for (char *tok = strtok(combined, "/"); tok; tok = strtok(NULL, "/")) {
    if (0 == strcmp(tok, ".")) {
      continue;
    }
    if (0 == strcmp(tok, "..")) {
      if (depth > 0) {
        depth--;
      }
      continue;
    }
    if (depth < (int)(sizeof(segments) / sizeof(segments[0]))) {
      segments[depth++] = tok;
    }
  }

  size_t pos = 0;
  out[pos++] = '/';
  for (int i = 0; i < depth; i++) {
    size_t len = strlen(segments[i]);
    if (pos > 1) {
      if (pos + 1 >= out_size) {
        break;
      }
      out[pos++] = '/';
    }
    if (pos + len >= out_size) {
      len = out_size - pos - 1;
    }
    memcpy(out + pos, segments[i], len);
    pos += len;
  }

  out[pos] = '\0';
  return pos;
}

size_t path_canonical(const char *in, char *out, size_t out_size) {
  if (out_size < 2) {
    return 0;
  }
  bool absolute = ('/' == in[0]);

  const char *segments[64];
  size_t lengths[64];
  size_t depth = 0;

  for (const char *p = in; *p;) {
    while ('/' == *p) {
      p++;
    }
    const char *start = p;
    while (*p && '/' != *p) {
      p++;
    }
    size_t len = (size_t)(p - start);
    if (0 == len || (1 == len && '.' == start[0])) {
      continue;
    }
    if (2 == len && '.' == start[0] && '.' == start[1]) {
      if (depth > 0) {
        depth--;
      }
      continue;
    }
    if (depth == sizeof(segments) / sizeof(segments[0])) {
      return 0;
    }
    segments[depth] = start;
    lengths[depth] = len;
    depth++;
  }

  size_t pos = 0;
  if (absolute) {
    out[pos++] = '/';
  }
  for (size_t i = 0; i < depth; i++) {
    if (pos > (absolute ? 1u : 0u)) {
      if (pos + 1 >= out_size) {
        return 0;
      }
      out[pos++] = '/';
    }
    if (pos + lengths[i] >= out_size) {
      return 0;
    }
    memcpy(out + pos, segments[i], lengths[i]);
    pos += lengths[i];
  }
  if (0 == pos) {
    out[pos++] = absolute ? '/' : '.';
  }
  out[pos] = '\0';
  return pos;
}

int path_resolve_for_fs(const char *path, char *scratch, size_t scratch_size,
                        int *out_fd, const char **out_remainder) {
  if (0 != mount_table_resolve(path, out_fd, out_remainder)) {
    if (0 == path_make_absolute(path, scratch, scratch_size)) {
      errno = ENAMETOOLONG;
      return -1;
    }
    if (0 != mount_table_resolve(scratch, out_fd, out_remainder)) {
      return -1;
    }
  }
  if (strlen(*out_remainder) >= FS_PATH_MAX) {
    errno = ENAMETOOLONG;
    return -1;
  }
  return 0;
}
