// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef NETINET_TCP_H
#define NETINET_TCP_H

// netd never delays a segment to coalesce it, so this reads 1 and setting it
// changes nothing.
#define TCP_NODELAY 1

#endif // NETINET_TCP_H
