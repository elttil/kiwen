// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef COMPLETE_H
#define COMPLETE_H
#include <stdbool.h>
#include <tb/sb.h>

// True if it printed a listing, which leaves the caller to redraw the line.
bool complete_line(struct sb *line, bool list);
#endif // COMPLETE_H
