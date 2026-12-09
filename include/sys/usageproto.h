// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef SYS_USAGEPROTO_H
#define SYS_USAGEPROTO_H
#ifdef __cplusplus
extern "C" {
#endif
#include <sys/fsproto.h>
#include <sys/usage.h>
#include <typedefs.h>

// usaged's FS_OP_CTL protocol, on a connection opened at "/ipc/usage".
// A userland-only agreement; the kernel calls are in sys/usage.h.

enum usage_op {
  // Reply: struct usage_system.
  USAGE_OP_SYSTEM = 1,
  // Reply: struct usage_processes_reply, records from `index` on. index 0
  // takes a fresh snapshot; a later index pages through that same one.
  USAGE_OP_PROCESSES,
  // Reply: struct usage_log_reply, the console from byte `index` on.
  USAGE_OP_LOG,
};

struct usage_request {
  u32 op; // enum usage_op
  u32 reserved;
  u64 index;
};
_Static_assert(16 == sizeof(struct usage_request), "usage_request is ABI");

#define USAGE_RECORDS_PER_REPLY                                                \
  ((FS_DATA_MAX - 2 * sizeof(u64)) / sizeof(struct usage_process))

struct usage_processes_reply {
  u64 total; // records in the snapshot, not in this reply
  u64 count;
  struct usage_process records[USAGE_RECORDS_PER_REPLY];
};
_Static_assert(sizeof(struct usage_processes_reply) <= FS_DATA_MAX,
               "a reply fits fs_reply.data");

struct usage_log_reply {
  struct usage_log_span span;
  char data[FS_DATA_MAX - sizeof(struct usage_log_span)];
};
_Static_assert(sizeof(struct usage_log_reply) == FS_DATA_MAX,
               "a reply fits fs_reply.data");

#ifdef __cplusplus
}
#endif
#endif // SYS_USAGEPROTO_H
