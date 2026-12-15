// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <pwd.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static struct passwd entry;
static bool enumerated;

static const char *env_or(const char *name, const char *fallback) {
  const char *value = getenv(name);
  return (value && *value) ? value : fallback;
}

static struct passwd *the_user(void) {
  entry.pw_name = (char *)env_or("USER", "root");
  entry.pw_passwd = "x";
  entry.pw_uid = getuid();
  entry.pw_gid = getgid();
  entry.pw_gecos = entry.pw_name;
  entry.pw_dir = (char *)env_or("HOME", "/");
  entry.pw_shell = (char *)env_or("SHELL", "/bin/sh");
  return &entry;
}

struct passwd *getpwnam(const char *name) {
  struct passwd *pw = the_user();
  return (name && 0 == strcmp(name, pw->pw_name)) ? pw : NULL;
}

struct passwd *getpwuid(uid_t uid) {
  struct passwd *pw = the_user();
  return (uid == pw->pw_uid) ? pw : NULL;
}

struct passwd *getpwent(void) {
  if (enumerated) {
    return NULL;
  }
  enumerated = true;
  return the_user();
}

void setpwent(void) {
  enumerated = false;
}

void endpwent(void) {
  enumerated = false;
}
