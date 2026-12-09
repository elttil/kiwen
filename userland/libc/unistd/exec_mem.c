// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#include <tb/sv.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#include <mount_table.h>

struct sv *__getenv_array(size_t *length);
void __getenv_array_free(struct sv *env_array, size_t length);

int exec_mem(const void *addr, size_t length, char *const argv[]) {
  int argc = 0;
  for (; argv[argc]; argc++)
    ;

  struct sv *args = allocarray(sizeof(struct sv), argc);
  if (!args && argc > 0) {
    errno = ENOMEM;
    return -1;
  }
  for (int i = 0; i < argc; i++) {
    args[i] = C_TO_SV(argv[i]);
  }

  size_t env_array_length;
  struct sv *env_array = __getenv_array(&env_array_length);
  if (!env_array) {
    free(args);
    errno = ENOMEM;
    return -1;
  }

  size_t mounts_length;
  void *mounts = mount_table_export(&mounts_length);
  if (!mounts) {
    __getenv_array_free(env_array, env_array_length);
    free(args);
    errno = ENOMEM;
    return -1;
  }

  err_t err = sa_exec_mem(addr, length, args, argc, env_array, env_array_length,
                          mounts, mounts_length);
  free(mounts);
  __getenv_array_free(env_array, env_array_length);
  free(args);
  errno = error_to_errno(err);
  return -1;
}
