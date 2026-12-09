// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include "panel.h"

#include <stdio.h>

#define BAR_H 12
#define GRAPH_H 80
#define CPU_COLOR 0xFF6FBF73
#define MEM_COLOR 0xFF6FA8DC

static const char *const state_names[] = {"wait", "run", "dead"};

// A row the width of the layout, drawn by the caller, which the layout
// then steps over.
static struct ui_rect take_row(struct ui_ctx *ui, int h) {
  struct ui_rect r = {ui->origin_x + 8, ui->cursor_y, ui->content_w - 16, h};
  ui_spacer(ui, h + 4);
  return r;
}

static void bar(struct ui_ctx *ui, const char *label, u32 permille,
                ui_color fill, const char *right) {
  int h = ui_font_height(ui->font);
  struct ui_rect r = take_row(ui, h);
  int label_w = ui_font_advance(ui->font) * 6;
  int right_w = ui_font_advance(ui->font) * 11 + 8;
  ui_text(ui, r.x, r.y, label, ui_style.text);
  int bx = r.x + label_w;
  int bw = r.w - label_w - right_w;
  if (bw < 10) {
    bw = 10;
  }
  int by = r.y + (h - BAR_H) / 2;
  ui_fill(ui, bx, by, bw, BAR_H, ui_style.control_bg);
  ui_fill(ui, bx, by, (int)((u64)bw * permille / 1000), BAR_H, fill);
  ui_frame(ui, bx, by, bw, BAR_H, ui_style.bevel_dark);
  ui_text(ui, bx + bw + 8, r.y, right, ui_style.text);
}

static void format_kb(char *out, size_t n, u64 kb) {
  if (kb >= 100 * 1024) {
    snprintf(out, n, "%luM", (unsigned long)(kb / 1024));
  } else if (kb >= 1024) {
    snprintf(out, n, "%lu.%luM", (unsigned long)(kb / 1024),
             (unsigned long)(kb % 1024 * 10 / 1024));
  } else {
    snprintf(out, n, "%luK", (unsigned long)kb);
  }
}

static void graph(struct ui_ctx *ui, const struct sysmon_model *m) {
  struct ui_rect r = take_row(ui, GRAPH_H);
  ui_fill(ui, r.x, r.y, r.w, r.h, ui_style.control_active);
  for (int q = 1; q < 4; q++) {
    ui_fill(ui, r.x, r.y + r.h * q / 4, r.w, 1, ui_style.control_bg);
  }
  // Newest at the right edge, one column per sample.
  int step = r.w / SYSMON_HISTORY;
  if (step < 1) {
    step = 1;
  }
  for (int i = 0; i < m->history_len; i++) {
    int slot = (m->history_head + i) % SYSMON_HISTORY;
    int x = r.x + r.w - (m->history_len - i) * step;
    if (x < r.x) {
      continue;
    }
    int ch = (int)((u64)(r.h - 2) * m->cpu_history[slot] / 1000);
    ui_fill(ui, x, r.y + r.h - 1 - ch, step, ch, CPU_COLOR);
    int my = r.y + r.h - 2 - (int)((u64)(r.h - 3) * m->mem_history[slot] /
                                    1000);
    ui_fill(ui, x, my, step, 2, MEM_COLOR);
  }
  ui_frame(ui, r.x, r.y, r.w, r.h, ui_style.bevel_dark);
}

void sysmon_panel(struct ui_ctx *ui, const struct sysmon_model *m) {
  char line[96];
  if (!m->have_sample) {
    ui_label(ui, "Waiting for /ipc/usage...");
    return;
  }
  const struct usage_system *s = &m->sys;

  u64 up = s->uptime_us / 1000000;
  snprintf(line, sizeof(line), "Up %lum %02lus   %lu processes",
           (unsigned long)(up / 60), (unsigned long)(up % 60),
           (unsigned long)m->proc_total);
  ui_label(ui, line);
  ui_spacer(ui, 4);

  for (int c = 0; c < USAGE_MAX_CORES; c++) {
    if (!(m->cores_online & ((u64)1 << c))) {
      continue;
    }
    char label[16], pct[16];
    snprintf(label, sizeof(label), "cpu%d", c);
    snprintf(pct, sizeof(pct), "%3u%%", m->core_permille[c] / 10);
    bar(ui, label, m->core_permille[c], CPU_COLOR, pct);
  }

  u64 total_kb = s->total_frames * 4;
  u64 used_kb = (s->total_frames - s->free_frames) * 4;
  char used[24], total[24], heap[24], tables[24];
  format_kb(used, sizeof(used), used_kb);
  format_kb(total, sizeof(total), total_kb);
  format_kb(heap, sizeof(heap), s->kheap_pages * 4);
  format_kb(tables, sizeof(tables), s->page_table_bytes / 1024);
  snprintf(line, sizeof(line), "%s/%s", used, total);
  bar(ui, "mem", total_kb ? (u32)(used_kb * 1000 / total_kb) : 0, MEM_COLOR,
      line);
  snprintf(line, sizeof(line), "kernel heap %s   page tables %s", heap,
           tables);
  ui_label(ui, line);
  ui_spacer(ui, 4);

  snprintf(line, sizeof(line), "Last %d s: cpu (bars), memory (line)",
           m->history_len);
  ui_label(ui, line);
  graph(ui, m);

  snprintf(line, sizeof(line), "%5s %5s %8s %8s %-5s %s", "PID", "CPU%",
           "PRIVATE", "SHARED", "STATE", "NAME");
  ui_label(ui, line);
  int list_h = ui->fb_h - ui->cursor_y - 8;
  if (list_h < 60) {
    list_h = 60;
  }
  ui_scroll_begin(ui, UI_ID, list_h);
  for (int i = 0; i < m->proc_count; i++) {
    const struct sysmon_proc *p = &m->procs[i];
    char priv[24], shr[24];
    format_kb(priv, sizeof(priv), p->private_kb);
    format_kb(shr, sizeof(shr), p->shared_kb);
    snprintf(line, sizeof(line), "%5lu %3u.%u %8s %8s %-5s %s",
             (unsigned long)p->pid, p->cpu_permille / 10, p->cpu_permille % 10,
             priv, shr, p->state < 3 ? state_names[p->state] : "?", p->name);
    ui_label(ui, line);
  }
  ui_scroll_end(ui);
}
