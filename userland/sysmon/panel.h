// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef SYSMON_PANEL_H
#define SYSMON_PANEL_H
#include "../libui/ui.h"
#include "model.h"

// One frame of the monitor. Platform-free: the program and the headless
// renderer both call exactly this.
void sysmon_panel(struct ui_ctx *ui, const struct sysmon_model *m);

#endif // SYSMON_PANEL_H
