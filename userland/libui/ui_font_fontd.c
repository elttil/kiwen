// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include "ui.h"

#include <async_fs.h>
#include <fcntl.h>
#include <stdio.h>
#include <sys/fontproto.h>
#include <sys/mman.h>
#include <unistd.h>

err_t ui_font_open_fontd(struct ui_font *f, const char *face, int px) {
  char path[128];
  snprintf(path, sizeof(path), "/ipc/font/%s/%d", face, px);
  int req;
  int connection;
  int ctl;
  int atlas_od;
  void *atlas = NULL;
  size_t bytes;
  err_t e;
  if (ERROR_SUCCESS !=
      (e = open_async_status(path, O_RDWR, &req, &connection))) {
    return e;
  }
  if (ERROR_SUCCESS !=
      (e = open_result_status(req, connection, &ctl, FS_REPLY_TIMEOUT_MS))) {
    return e;
  }

  if (ERROR_SUCCESS !=
      (e = open_async_on_status(ctl, "atlas", O_RDONLY, &req, &connection))) {
    goto err_ctl;
  }
  if (ERROR_SUCCESS != (e = open_result_status(req, connection, &atlas_od,
                                               FS_REPLY_TIMEOUT_MS))) {
    goto err_ctl;
  }

  // Two maps: the region's length is in its header. Read/write because it
  // is shared memory rather than a file; nothing here writes to it.
  if (ERROR_SUCCESS !=
      (e = sa_mmap(NULL, sizeof(struct font_atlas), PROT_READ | PROT_WRITE,
                   MAP_SHARED, atlas_od, 0, &atlas))) {
    goto err_atlas_od;
  }
  bytes = ((struct font_atlas *)atlas)->sheet_offset +
          ((struct font_atlas *)atlas)->sheet_bytes;
  UNUSED(sa_munmap(atlas, sizeof(struct font_atlas)));

  if (ERROR_SUCCESS != (e = sa_mmap(NULL, bytes, PROT_READ | PROT_WRITE,
                                    MAP_SHARED, atlas_od, 0, &atlas))) {
    goto err_atlas_od;
  }
  close(atlas_od); // the mapping holds its own reference

  if (ERROR_SUCCESS != (e = ui_font_from_atlas(f, atlas, ctl))) {
    goto err_atlas;
  }
  f->atlas_bytes = bytes;
  return ERROR_SUCCESS;
err_atlas:
  UNUSED(sa_munmap(atlas, bytes));
  close(ctl);
  return e;
err_atlas_od:
  close(atlas_od);
err_ctl:
  close(ctl);
  return e;
}

err_t ui_font_open(struct ui_font *f, const char *face, int px) {
  return ui_font_open_fontd(f, face, px);
}
