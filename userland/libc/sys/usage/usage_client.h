// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef USAGE_CLIENT_H
#define USAGE_CLIENT_H
#include <stdbool.h>
#include <sys/types.h>
#include <sys/usage.h>

// What usaged reports, for the POSIX calls that name processes by pid or
// ask about the machine. False if usaged could not be asked.
bool usage_client_process(pid_t pid, struct usage_process *out, bool *found);
bool usage_client_system(struct usage_system *out);

#endif
