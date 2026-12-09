// SPDX-License-Identifier: 0BSD
// Copyright (C) 2023-2026 Anton Kling <anton@kling.gg>
#ifndef IOCTL_H
#define IOCTL_H
#ifdef __cplusplus
extern "C" {
#endif
#define TIOCGWINSZ 0
struct winsize {
  unsigned short ws_row;
  unsigned short ws_col;
  unsigned short ws_xpixel;
  unsigned short ws_ypixel;
};

#ifndef KERNEL
int ioctl(int fd, unsigned long request, ...);
#endif

#ifdef __cplusplus
}
#endif
#endif // IOCTL_H
