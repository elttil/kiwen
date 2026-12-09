// SPDX-License-Identifier: 0BSD
// Copyright (C) 2023-2026 Anton Kling <anton@kling.gg>
#ifndef CTYPE_H
#define CTYPE_H
#ifdef __cplusplus
extern "C" {
#endif

int isspace(int c);
int isascii(int c);
int toupper(int c);
int tolower(int c);
int isdigit(int c);
int isalpha(int c);
int isxdigit(int c);
int ispunct(int c);
int isalnum(int c);
int isprint(int c);
int isupper(int c);
int islower(int c);
int isgraph(int c);
int isblank(int c);
int iscntrl(int c);
#ifdef __cplusplus
}
#endif
#endif
