// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
// Renders the monitor headlessly from synthetic samples and writes a PPM.
//
//   ./sysmon-shot out.ppm
#include "panel.h"

#include "../libui/backend_headless.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static void *read_file(const char *path, size_t *out_len) {
  FILE *f = fopen(path, "rb");
  if (!f) {
    return NULL;
  }
  fseek(f, 0, SEEK_END);
  long n = ftell(f);
  fseek(f, 0, SEEK_SET);
  void *buf = malloc((size_t)n);
  if (!buf || fread(buf, 1, (size_t)n, f) != (size_t)n) {
    free(buf);
    fclose(f);
    return NULL;
  }
  fclose(f);
  *out_len = (size_t)n;
  return buf;
}

#define NPROC 12

static const char *const names[NPROC] = {
    "init",  "ps2d",    "fbd",       "ext2fsd", "ahcid",    "usaged",
    "netd",  "fontd",   "wmx",       "terminal", "settings", "sysmon"};

int main(int argc, char **argv) {
  const char *out = (argc > 1) ? argv[1] : "sysmon.ppm";
  const char *font_path = getenv("UI_FONT")
                              ? getenv("UI_FONT")
                              : "../../thirdparty/fonts/Iosevka-Regular.ttf";
  size_t ttf_len;
  void *ttf = read_file(font_path, &ttf_len);
  if (!ttf) {
    fprintf(stderr, "could not read %s\n", font_path);
    return 1;
  }
  struct ui_font font_storage;
  struct ui_font *font = &font_storage;
  err_t e;
  if (ERROR_SUCCESS != (e = ui_font_load(font, ttf, ttf_len, 15))) {
    fprintf(stderr, "could not load the font: error %d\n", e);
    return 1;
  }

  static struct sysmon_model m;
  sysmon_model_init(&m);
  struct usage_system sys;
  memset(&sys, 0, sizeof(sys));
  sys.cores_online = 0xF;
  sys.total_frames = 262144;
  sys.kheap_pages = 160;
  sys.page_table_bytes = 7 << 20;
  struct usage_process procs[NPROC];
  memset(procs, 0, sizeof(procs));
  for (int i = 0; i < NPROC; i++) {
    procs[i].pid = (u64)i + 1;
    procs[i].parent_pid = i ? 1 : 0;
    procs[i].private_frames = 40 + (u64)i * 37;
    procs[i].shared_frames = (8 == i) ? 4096 : 0;
    procs[i].name_length = (u32)strlen(names[i]);
    memcpy(procs[i].name, names[i], procs[i].name_length);
  }

  // 90 one-second samples with a load that swells and falls, so the graph
  // and every bar have something to show.
  for (int t = 0; t <= 90; t++) {
    u64 step = 1000000;
    sys.uptime_us += step;
    for (int c = 0; c < 4; c++) {
      u64 load = (u64)((t * 7 + c * 23) % 100);
      sys.core_busy_us[c] += step * load / 100;
      sys.core_idle_us[c] += step * (100 - load) / 100;
    }
    sys.free_frames = 262144 - 60000 - (u64)(t * 300);
    for (int i = 0; i < NPROC; i++) {
      procs[i].cpu_us += step * (u64)((i * 13 + t) % 40) / 100;
    }
    sysmon_model_sample(&m, &sys, procs, NPROC, NPROC);
  }

  struct ui_backend backend;
  struct headless_ctx *hl = backend_headless_init(&backend, 480, 560);
  struct ui_ctx ui;
  ui_init(&ui, backend, font);
  ui_begin(&ui);
  sysmon_panel(&ui, &m);
  ui_end(&ui);

  if (!backend_headless_write_ppm(hl, out)) {
    fprintf(stderr, "could not write %s\n", out);
    return 1;
  }
  printf("wrote %s\n", out);
  return 0;
}
