// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <tb/sv.h>

char **environ = NULL;

// The array libc allocated. A program may point environ at its own.
static char **owned = NULL;
static size_t owned_capacity = 0;
// False once entries libc did not malloc() may be in the array.
static bool owns_strings = true;

static size_t env_count(void) {
  size_t n = 0;
  for (; environ && environ[n]; n++)
    ;
  return n;
}

char **__env_find(const char *name) {
  size_t length = strlen(name);
  for (char **e = environ; e && *e; e++) {
    if (0 == strncmp(*e, name, length) && '=' == (*e)[length]) {
      return e;
    }
  }
  return NULL;
}

static bool env_reserve(size_t count) {
  if (environ == owned && count + 1 <= owned_capacity) {
    return true;
  }
  size_t capacity = (count + 1) * 2;
  char **array = malloc(sizeof(char *) * capacity);
  if (!array) {
    return false;
  }
  size_t n = env_count();
  if (n > 0) {
    memcpy(array, environ, sizeof(char *) * n);
  }
  array[n] = NULL;
  if (environ == owned) {
    free(owned);
  } else if (environ) {
    owns_strings = false;
  }
  environ = owned = array;
  owned_capacity = capacity;
  return true;
}

void __getenv_array_free(struct sv *env_array, size_t length) {
  if (!env_array) {
    return;
  }
  for (size_t i = 0; i < length; i++) {
    free((void *)sv_buffer(env_array[i]));
  }
  free(env_array);
}

struct sv *__getenv_array(size_t *length) {
  size_t n = env_count();
  struct sv *array = malloc(sizeof(struct sv) * (n ? n : 1));
  if (!array) {
    return NULL;
  }
  for (size_t i = 0; i < n; i++) {
    char *copy = strdup(environ[i]);
    if (!copy) {
      __getenv_array_free(array, i);
      return NULL;
    }
    array[i] = sv_init(copy, strlen(copy));
  }
  if (length) {
    *length = n;
  }
  return array;
}

int setenv(const char *name, const char *value, int overwrite) {
  if (NULL == name || '\0' == name[0] || NULL != strchr(name, '=')) {
    errno = EINVAL;
    return -1;
  }

  char **existing = __env_find(name);
  if (existing && !overwrite) {
    return 0;
  }

  size_t length = strlen(name) + 1 + strlen(value) + 1;
  char *entry = malloc(length);
  if (!entry) {
    errno = ENOMEM;
    return -1;
  }
  snprintf(entry, length, "%s=%s", name, value);

  if (existing) {
    if (environ == owned && owns_strings) {
      free(*existing);
    }
    *existing = entry;
    return 0;
  }

  size_t n = env_count();
  if (!env_reserve(n + 1)) {
    free(entry);
    errno = ENOMEM;
    return -1;
  }
  environ[n] = entry;
  environ[n + 1] = NULL;
  return 0;
}

int unsetenv(const char *name) {
  if (NULL == name || '\0' == name[0] || NULL != strchr(name, '=')) {
    errno = EINVAL;
    return -1;
  }
  char **e;
  while (NULL != (e = __env_find(name))) {
    if (environ == owned && owns_strings) {
      free(*e);
    }
    for (; *e; e++) {
      e[0] = e[1];
    }
  }
  return 0;
}

// POSIX: `string` itself, not a copy, becomes part of the environment.
int putenv(char *string) {
  char *eq = strchr(string, '=');
  if (NULL == eq || eq == string) {
    errno = EINVAL;
    return -1;
  }
  size_t name_length = (size_t)(eq - string);
  for (char **e = environ; e && *e; e++) {
    if (0 == strncmp(*e, string, name_length) && '=' == (*e)[name_length]) {
      if (environ == owned && owns_strings) {
        free(*e);
      }
      *e = string;
      owns_strings = false;
      return 0;
    }
  }
  size_t n = env_count();
  if (!env_reserve(n + 1)) {
    errno = ENOMEM;
    return -1;
  }
  environ[n] = string;
  environ[n + 1] = NULL;
  owns_strings = false;
  return 0;
}
