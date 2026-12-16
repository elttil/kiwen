// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <stdbool.h>
#include <sys/mman.h>
#include <unistd.h>

bool __mount_table_holds_od(int od);
void __mount_table_replace_od(int old_od, int new_od);
void __default_allocator_replace(int old_od, int new_od);
bool __pthread_main_holds_od(int od);
void __pthread_main_replace_od(int old_od, int new_od);
bool __pthread_live_holds_od(int od);
void __pthread_live_replace_od(int old_od, int new_od);
bool __fs_buffer_holds_od(int od);
void __fs_buffer_replace_od(int old_od, int new_od);

// The ods libc holds for itself, which the program never opened.
static bool is_internal(int od) {
  if (od < 0) {
    return false;
  }
  return od == sa_default_allocator() || __mount_table_holds_od(od) ||
         __pthread_main_holds_od(od) || __pthread_live_holds_od(od) ||
         __fs_buffer_holds_od(od);
}

static void replace_internal(int old_od, int new_od) {
  __mount_table_replace_od(old_od, new_od);
  __default_allocator_replace(old_od, new_od);
  __pthread_main_replace_od(old_od, new_od);
  __pthread_live_replace_od(old_od, new_od);
  __fs_buffer_replace_od(old_od, new_od);
}

err_t __internal_od_move(int od, bool *out_moved) {
  *out_moved = false;
  if (!is_internal(od)) {
    return ERROR_SUCCESS;
  }
  int moved;
  // Above 0-2: a program refills stdin, stdout and stderr by closing and
  // reopening, and must get the same number back.
  TRY(sa_dup(od, STDERR_FILENO + 1, &moved));
  replace_internal(od, moved);
  *out_moved = true;
  return ERROR_SUCCESS;
}
