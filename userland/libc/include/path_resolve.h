// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef _PATH_RESOLVE_H
#define _PATH_RESOLVE_H
#ifdef __cplusplus
extern "C" {
#endif

#include <stddef.h>

// Joins `in` against the current working directory when it is
// relative, and collapses "."/".."/empty segments either way. `out`
// always ends up absolute and normalized. Returns the length written,
// or 0 if `out_size` was too small to hold even "/".
size_t path_make_absolute(const char *in, char *out, size_t out_size);

// Canonical form of a mount prefix, so "/var/www/" and "/var//www/." compare
// equal. Returns the length, or 0 if `out_size` was too small. For
// comparison only: it drops the trailing slash that "/ipc/" needs.
size_t path_canonical(const char *in, char *out, size_t out_size);

// mount_table_resolve() for a path that may be relative to the cwd. Tries
// `path` verbatim first: a mount prefix such as "pci/" need not be absolute.
// `out_remainder` may point into `scratch`. -1 if no mount claims the path.
int path_resolve_for_fs(const char *path, char *scratch, size_t scratch_size,
                        int *out_fd, const char **out_remainder);

#ifdef __cplusplus
}
#endif
#endif
