// SPDX-License-Identifier: 0BSD
// Copyright (C) 2023-2026 Anton Kling <anton@kling.gg>
#ifndef AST_H
#define AST_H
#include <tb/sv.h>
#include "lexer.h"

typedef enum {
  AST_VALUE_STRING,
} ast_value_type_t;

struct AST_VALUE {
  ast_value_type_t type;
  union {
    struct sv string;
  };
};

typedef enum {
  AST_COMMAND,
  AST_SET,
  AST_EXPRESSION,
  AST_CONDITIONAL_AND,
  AST_CONDITIONAL_NOT,
} ast_type_t;

struct AST {
  ast_type_t type;
  struct AST_VALUE val;
  struct AST *children;
  struct AST *pipe_rhs; // in "func1 | func2" func2 is the piped rhs
  int file_out_fd_to_use;
  int file_out_append;
  int should_background;
  struct sv file_out; // in "func1 > file.txt" file.txt is the file_out
  struct AST *next;
};

void free_ast(struct AST *ast);
bool generate_ast(struct TOKEN *token, struct AST **out);
#endif // AST_H
