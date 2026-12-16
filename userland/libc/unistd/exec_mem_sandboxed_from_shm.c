// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <stdlib.h>
#include <string.h>
#include <tb/sv.h>
#include <unistd.h>

#include <mount_table.h>
#include <sandbox.h>
#include <sys/mman.h>

struct sv *__getenv_array(size_t *length);
void __getenv_array_free(struct sv *env_array, size_t length);

int exec_mem_sandboxed_from_shm(int shm, size_t length, char *const argv[],
                                const struct sandbox *sandbox) {
  struct sandbox_resolved resolved;
  if (-1 == __sandbox_resolve(sandbox, &resolved)) {
    UNUSED(sa_close(shm));
    return -1;
  }

  int argc = 0;
  for (; argv[argc]; argc++)
    ;

  struct sv *args = allocarray(sizeof(struct sv), argc);
  if (!args && argc > 0) {
    UNUSED(sa_close(shm));
    __sandbox_resolved_abandon(&resolved);
    __sandbox_resolved_free(&resolved);
    errno = ENOMEM;
    return -1;
  }
  for (int i = 0; i < argc; i++) {
    args[i] = C_TO_SV(argv[i]);
  }

  int error = 0;
  err_t err;
  void *blob = NULL;
  size_t mounts_length;
  int allocator;
  size_t env_array_length;
  struct sv *env_array = __getenv_array(&env_array_length);
  if (!env_array) {
    error = ENOMEM;
    goto abandon;
  }

  blob = mount_table_serialize_alloc(resolved.table, resolved.count,
                                     &mounts_length);
  if (!blob) {
    error = ENOMEM;
    goto abandon;
  }
  // Read before the table goes: the image belongs to the process about to
  // run, so it is charged to the allocator that process will hold.
  if (!__sandbox_table_allocator(resolved.table, resolved.count, &allocator)) {
    error = error_to_errno(ERROR_NO_ALLOCATOR);
    goto abandon;
  }

  // Strip last: the allocations above are charged to an allocator the strip
  // may close.
  if (sandbox->strip_other_ods) {
    // The exec consumes shm, so it survives the strip whatever `sandbox`
    // says; __sandbox_resolve() reserved its slot.
    resolved.keep[resolved.keep_count++] = shm;
    if (-1 == close_all_except(resolved.keep, resolved.keep_count)) {
      error = errno;
      goto abandon;
    }
  }
  __sandbox_resolved_free(&resolved);

  err = sa_exec_shm_from(allocator, shm, length, args, argc, env_array,
                         env_array_length, blob, mounts_length);
  free(blob);
  __getenv_array_free(env_array, env_array_length);
  free(args);
  errno = error_to_errno(err);
  return -1;

abandon:
  UNUSED(sa_close(shm));
  __sandbox_resolved_abandon(&resolved);
  __sandbox_resolved_free(&resolved);
  free(blob);
  if (env_array) {
    __getenv_array_free(env_array, env_array_length);
  }
  free(args);
  errno = error;
  return -1;
}
