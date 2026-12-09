// SPDX-License-Identifier: 0BSD
// Copyright (C) 2023-2026 Anton Kling <anton@kling.gg>
#include <error.h>
#include <stdio.h>
#include <stdlib.h>

// https://pubs.opengroup.org/onlinepubs/9699919799/functions/abort.html
void abort(void) {
  printf("aborting!!!!\n");
  sa_assert_check(0);
  for (;;)
    ;
}
