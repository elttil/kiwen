// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <time.h>

int __internal_abstime_to_relative(const struct timespec *abstime,
                                   struct timespec *relative);
