// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <unistd.h>

int channel(int *out_reader, int *out_writer) {
  err_t r;
  if (ERROR_SUCCESS != (r = sa_channel(out_reader, out_writer))) {
    errno = error_to_errno(r);
    return -1;
  }
  return 0;
}
