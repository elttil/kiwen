// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef FEATURES_H
#define FEATURES_H
#ifdef __cplusplus
extern "C" {
#endif

// The __-spellings keep a macro named "weak" from expanding inside it.
#ifndef weak_alias
#define weak_alias(old, new)                                                   \
  extern __typeof(old) new __attribute__((__weak__, __alias__(#old)))
#endif

#ifndef hidden
#define hidden
#endif

#ifdef __cplusplus
}
#endif
#endif // FEATURES_H
