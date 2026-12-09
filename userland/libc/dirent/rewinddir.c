// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <dirent.h>

void rewinddir(DIR *dir) {
  dir->cookie = 0;
  dir->batch_used = 0;
  dir->batch_pos = 0;
  dir->server_done = -1 == dir->fd;
  dir->mount_next = 0;
  dir->mount_seen = 0;
}
