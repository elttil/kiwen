// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef FEATURES_H
#define FEATURES_H
#ifdef __cplusplus
extern "C" {
#endif

// The handful of attribute macros musl's internal headers and math
// sources expect. musl keeps these in src/include/features.h, which
// shadows the public one during its own build; written out here
// instead so the ported sources compile unmodified.

// A second, weak name for an existing symbol (pow10 for exp10, and so
// on). Standard GCC idiom.
// The __-spellings are deliberate: a plain "weak" inside the attribute
// would itself be macro-expanded if anything defines "weak".
#ifndef weak_alias
#define weak_alias(old, new)                                                   \
  extern __typeof(old) new __attribute__((__weak__, __alias__(#old)))
#endif

// musl marks internal symbols hidden when building the library. We
// link everything statically into each binary, so there is nothing to
// hide and this expands to nothing.
#ifndef hidden
#define hidden
#endif

#ifdef __cplusplus
}
#endif
#endif // FEATURES_H
