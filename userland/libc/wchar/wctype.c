// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <ctype.h>
#include <string.h>
#include <wctype.h>

#define ASCII_CLASS(name, test)                                                \
  int name(wint_t c) {                                                         \
    return c < 0x80 && test((int)c);                                           \
  }

ASCII_CLASS(iswalnum, isalnum)
ASCII_CLASS(iswalpha, isalpha)
ASCII_CLASS(iswblank, isblank)
ASCII_CLASS(iswcntrl, iscntrl)
ASCII_CLASS(iswdigit, isdigit)
ASCII_CLASS(iswgraph, isgraph)
ASCII_CLASS(iswlower, islower)
ASCII_CLASS(iswprint, isprint)
ASCII_CLASS(iswpunct, ispunct)
ASCII_CLASS(iswspace, isspace)
ASCII_CLASS(iswupper, isupper)
ASCII_CLASS(iswxdigit, isxdigit)

wint_t towlower(wint_t c) {
  return (c < 0x80) ? (wint_t)tolower((int)c) : c;
}

wint_t towupper(wint_t c) {
  return (c < 0x80) ? (wint_t)toupper((int)c) : c;
}

static const char *const class_names[] = {"alnum", "alpha", "blank", "cntrl",
                                          "digit", "graph", "lower", "print",
                                          "punct", "space", "upper", "xdigit"};
static int (*const class_tests[])(wint_t) = {
    iswalnum, iswalpha, iswblank, iswcntrl, iswdigit, iswgraph,
    iswlower, iswprint, iswpunct, iswspace, iswupper, iswxdigit};

wctype_t wctype(const char *name) {
  for (int i = 0; i < (int)(sizeof(class_names) / sizeof(*class_names)); i++) {
    if (0 == strcmp(name, class_names[i])) {
      return i + 1;
    }
  }
  return 0;
}

int iswctype(wint_t c, wctype_t type) {
  if (type < 1 || type > (int)(sizeof(class_tests) / sizeof(*class_tests))) {
    return 0;
  }
  return class_tests[type - 1](c);
}

wctrans_t wctrans(const char *name) {
  if (0 == strcmp(name, "tolower")) {
    return 1;
  }
  if (0 == strcmp(name, "toupper")) {
    return 2;
  }
  return 0;
}

wint_t towctrans(wint_t c, wctrans_t t) {
  return (1 == t) ? towlower(c) : (2 == t) ? towupper(c) : c;
}
