// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef SANDBOX_H
#define SANDBOX_H
#ifdef __cplusplus
extern "C" {
#endif
#include <mount_table.h>
#include <stdbool.h>
#include <stddef.h>

// A capability set, applied either to a child at exec
// (exec_mem_sandboxed()/execv_sandboxed(), unistd.h) or to the caller
// itself (sandbox_enter()).
//
// Keeps nothing by default, fd 1 included: a caller that wants to go on
// logging has to say so, and omitting it is silent.
struct sandbox {
  struct sandbox_mount *mounts;
  size_t mounts_count;
  size_t mounts_cap;

  // A multiset. sandbox_add_mount() pushes one entry per name and
  // sandbox_revoke() removes one, so an fd two names share closes only
  // when the last of them goes.
  int *keep_ods;
  size_t keep_count;
  size_t keep_cap;

  bool strip_other_ods;
};

struct sandbox_mount {
  char dest[MOUNT_PREFIX_MAX];
  char source[MOUNT_PREFIX_MAX]; // "" when fd is already known
  int fd;                        // -1 until sandbox_enter() opens source
  int flags;
};

// An uninitialized struct sandbox is not a valid one.
void sandbox_init(struct sandbox *sandbox);
// sandbox_init() plus sandbox_keep_allocator(), and never more: a default
// that grows is a sandbox keeping what it does not name.
void sandbox_init_base(struct sandbox *sandbox);
void sandbox_free(struct sandbox *sandbox);

// Back to the sandbox_init() state with the buffers kept. Drops the
// keep list too, so a later phase has to restate fd 1.
void sandbox_clear(struct sandbox *sandbox);

void sandbox_strip_other_fds(struct sandbox *sandbox);
// Last call wins against the implicit strip the three functions below
// set.
void sandbox_keep_all_fds(struct sandbox *sandbox);

int sandbox_keep_od(struct sandbox *sandbox, int fd);
// One occurrence, not every one. -1 if `fd` is not in the list.
int sandbox_revoke_od(struct sandbox *sandbox, int fd);

// Grants an fd the caller already holds. `flags` is how it was opened;
// nothing enforces that, it only decides whether a later narrowing has
// to reopen.
int sandbox_add_mount(struct sandbox *sandbox, const char *prefix, int fd,
                      int flags);

// sandbox_add_mount() of the caller's own mount at exactly `prefix`, same od
// and flags. -1 if only a shorter prefix covers it; that is sandbox_bind().
int sandbox_keep_mount(struct sandbox *sandbox, const char *prefix);

// Names the caller's allocator at "/mem/self" so sandbox_enter() keeps
// charging it. Not for exec: a child's allocator is
// derived from its spawner's, never the spawner's own.
int sandbox_keep_allocator(struct sandbox *sandbox);

// `dest` comes to resolve to `source`, with `flags` as the most it
// will ever permit. Narrowing `flags` reopens rather than masks, so an
// fd held under no name cannot be narrowed.
//
// `source` resolves in sandbox_enter() against the namespace the
// caller still has then, so a bind must not be repeated verbatim after
// one: bind("/var/www", "/") twice composes /var/www/var/www.
int sandbox_bind(struct sandbox *sandbox, const char *source,
                 const char *dest, int flags);

// Matched canonically, so the spelling need not be identical. -1 if no
// entry matched. Takes effect at the next sandbox_enter(), and only
// revokes at all while strip_other_ods is set.
int sandbox_revoke(struct sandbox *sandbox, const char *dest);

// Irreversible: there is no sandbox_leave(). Anything holding an fd
// for the caller must be in the keep list or be created after this
// returns, an in-flight request's reply channel included.
int sandbox_enter(const struct sandbox *sandbox);

// libc internal: the allocator a resolved table names at "/mem/self", false
// if it names none. The sandboxed execs charge the child's image to it.
bool __sandbox_table_allocator(const struct mount_entry *table, size_t count,
                               int *out_allocator);

// libc internal: sandbox_enter() and the sandboxed exec functions share
// the step that opens a sandbox's deferred binds.
struct sandbox_resolved {
  struct mount_entry *table;
  size_t count;
  int *keep;
  size_t keep_count;
  // Only what this call opened. A reused bind contributes an fd that
  // must be kept but must not be closed on abandon.
  int *opened;
  size_t opened_count;
};

// Opens every deferred bind against the caller's current namespace. On
// failure nothing has been opened and nothing dropped.
int __sandbox_resolve(const struct sandbox *sandbox,
                      struct sandbox_resolved *out);
void __sandbox_resolved_abandon(struct sandbox_resolved *resolved);
void __sandbox_resolved_free(struct sandbox_resolved *resolved);

#ifdef __cplusplus
}
#endif
#endif // SANDBOX_H
