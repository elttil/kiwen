// SPDX-License-Identifier: 0BSD
// Copyright (C) 2023-2026 Anton Kling <anton@kling.gg>
#ifndef LEXER_H
#define LEXER_H
#include <stdbool.h>
#include <stddef.h>
#include <tb/sb.h>
#include <tb/sv.h>
// #include <tb/sv.h>

typedef enum {
  TOKEN_CHARS,
  TOKEN_AND,
  TOKEN_NOT,
  TOKEN_NOOP,
  TOKEN_PIPE,
  TOKEN_STREAM,
  TOKEN_STREAM_APPEND,
  TOKEN_BACKGROUND,
  TOKEN_EQUAL,
  TOKEN_NEWLINE,
} token_type_t;

struct TOKEN {
  token_type_t type;
  struct sv string_rep;
  struct TOKEN *next;
};

int is_special_char(char c);
bool lex(struct sv code, struct TOKEN **out);
void free_tokens(struct TOKEN *token);
#endif // LEXER_H
