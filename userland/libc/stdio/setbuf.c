// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <stdio.h>

void setbuf(FILE *stream, char *buf) {
  (void)setvbuf(stream, buf, buf ? _IOFBF : _IONBF, BUFSIZ);
}
