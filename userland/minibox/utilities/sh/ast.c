// SPDX-License-Identifier: 0BSD
// Copyright (C) 2023-2026 Anton Kling <anton@kling.gg>
#include "ast.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#ifdef USE_ARENA
#define ARENA_MALLOC_REPLACE_CTX actx
#include "arena.h"
#endif // USE_ARENA

void free_ast_command(struct AST *ast) {
  free_ast(ast->children);
  free_ast(ast->pipe_rhs);
}

void free_ast(struct AST *ast) {
  for (; ast;) {
    if (AST_COMMAND == ast->type) {
      free_ast_command(ast);
    }
    struct AST *old = ast;
    ast = ast->next;
    free(old);
  }
}

struct AST *allocate_ast(void) {
  struct AST *r = malloc(sizeof(struct AST));
  memset(r, 0, sizeof(struct AST));
  return r;
}

int token_get(struct TOKEN **token_ptr, token_type_t type) {
  struct TOKEN *token = *token_ptr;
  token = token->next;
  if (!token) {
    return 0;
  }

  if (type != token->type) {
    return 0;
  }
  *token_ptr = token;
  return 1;
}

int parse_set(struct TOKEN **token_ptr, struct AST *cur) {
  struct TOKEN *token = *token_ptr;
  if (TOKEN_CHARS != token->type) {
    return 0;
  }

  if (!sv_eq(C_TO_SV("export"), token->string_rep)) {
    return 0;
  }

  if (!token_get(&token, TOKEN_CHARS)) {
    return 0;
  }
  struct TOKEN *name = token;
  if (!token_get(&token, TOKEN_EQUAL)) {
    return 0;
  }
  if (!token_get(&token, TOKEN_CHARS)) {
    return 0;
  }
  struct TOKEN *value = token;
  if (!token_get(&token, TOKEN_NEWLINE)) {
    return 0;
  }
  token = token->next;

  cur->type = AST_SET;
  cur->val.type = AST_VALUE_STRING;
  cur->val.string = name->string_rep;

  cur->children = allocate_ast();
  struct AST *child = cur->children;
  child->type = AST_EXPRESSION;
  child->val.type = AST_VALUE_STRING;
  child->val.string = value->string_rep;

  *token_ptr = token;
  return 1;
}

typedef enum {
  PARSE_NO_MATCH,
  PARSE_OK,
  PARSE_ERROR,
} parse_result_t;

static parse_result_t parse_command(struct TOKEN **token_ptr,
                                    struct AST *cur) {
  struct TOKEN *token = *token_ptr;
  if (!token || TOKEN_CHARS != token->type) {
    return PARSE_NO_MATCH;
  }
  cur->type = AST_COMMAND;
  cur->val.type = AST_VALUE_STRING;
  cur->val.string = token->string_rep;
  if (token->next && TOKEN_CHARS == token->next->type) {
    token = token->next;
    cur->children = allocate_ast();
    struct AST *child = cur->children;
    for (;;) {
      child->type = AST_EXPRESSION;
      child->val.type = AST_VALUE_STRING;
      child->val.string = token->string_rep;
      if (!token->next) {
        break;
      }
      if (TOKEN_CHARS != token->next->type) {
        break;
      }
      token = token->next;
      child->next = allocate_ast();
      child = child->next;
    }
  }
  token = token->next;
  // Parse the stream modifier "prog > file.txt"
  if (token &&
      (TOKEN_STREAM == token->type || TOKEN_STREAM_APPEND == token->type)) {
    cur->file_out_append = (TOKEN_STREAM_APPEND == token->type);
    // TODO: Allow it to be modified
    cur->file_out_fd_to_use = STDOUT_FILENO;
    struct sv op = token->string_rep;
    token = token->next;
    if (!token || TOKEN_CHARS != token->type) {
      fprintf(stderr, "sh: expected a file name after %.*s\n", (int)op.length,
              op.s);
      return PARSE_ERROR;
    }
    cur->file_out = token->string_rep;
    token = token->next;
  }
  if (token && TOKEN_BACKGROUND == token->type) {
    cur->should_background = 1;
    token = token->next;
  }
  if (token && TOKEN_PIPE == token->type) {
    cur->pipe_rhs = allocate_ast();
    token = token->next;
    parse_result_t r = parse_command(&token, cur->pipe_rhs);
    if (PARSE_NO_MATCH == r) {
      fprintf(stderr, "sh: expected a command after |\n");
      return PARSE_ERROR;
    }
    if (PARSE_ERROR == r) {
      return PARSE_ERROR;
    }
  }
  if (token && TOKEN_NEWLINE == token->type) {
    token = token->next;
  }
  *token_ptr = token;
  return PARSE_OK;
}

bool generate_ast(struct TOKEN *token, struct AST **out) {
  struct AST *head = NULL;
  struct AST *prev = NULL;
  for (; token;) {
    struct AST *cur = allocate_ast();
    if (prev) {
      prev->next = cur;
    } else {
      head = cur;
    }
    prev = cur;
    parse_result_t r;
    if (parse_set(&token, cur)) {
    } else if (PARSE_OK == (r = parse_command(&token, cur))) {
    } else if (PARSE_ERROR == r) {
      free_ast(head);
      return false;
    } else if (TOKEN_AND == token->type) {
      cur->type = AST_CONDITIONAL_AND;
      token = token->next;
    } else if (TOKEN_NOT == token->type) {
      cur->type = AST_CONDITIONAL_NOT;
      token = token->next;
    } else {
      token = token->next;
    }
  }
  *out = head;
  return true;
}
