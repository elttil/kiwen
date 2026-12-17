// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
/* dmesg.c - the console since boot, kernel and serial writers both, from usaged

USE_DMESG(NEWTOY(dmesg, 0, TOYFLAG_BIN))

config DMESG
  bool "dmesg"
  default y
  help
    usage: dmesg

    Print the console since boot: what the kernel logged and what was
    written to the serial port.
*/

#define FOR_dmesg
#include "toys.h"
#include <async_fs.h>
#include <mount_table.h>
#include <sys/usageproto.h>

static struct usage_log_reply reply;

void dmesg_main(void) {
  int fd;
  const char *remainder;
  if (-1 == mount_table_resolve("/ipc/usage", &fd, &remainder)) {
    error_exit("no \"/ipc/usage\" in the mount table");
  }
  if ('\0' != *remainder) {
    error_exit("no \"/ipc/usage\" in the mount table");
  }
  struct usage_request req = {.op = USAGE_OP_LOG};
  for (;;) {
    size_t len;
    err_t e;
    if (ERROR_SUCCESS != (e = fs_control_once(fd, &req, sizeof(req), &reply,
                                              sizeof(reply), &len))) {
      error_exit("request failed: %s (%d)", error_name(e), e);
    }
    if (req.index < reply.span.position) {
      printf("[dmesg: %lu earlier bytes are gone]\n",
             (unsigned long)(reply.span.position - req.index));
    }
    if (0 == reply.span.length) {
      break;
    }
    fwrite(reply.data, 1, reply.span.length, stdout);
    req.index = reply.span.position + reply.span.length;
  }
}
