// SPDX-License-Identifier: 0BSD
// Copyright (C) 2022-2026 Anton Kling <anton@kling.gg>
#include <error.h>
#include <stdio.h>
/* General constants */
#define fd_stdin 0  /* standard in file descriptor */
#define fd_stdout 1 /* standard out file descriptor */
#define ASSERT_NOT_REACHED sa_assert_check(0);
/* END General constants */

/* CAT SETTINGS */
#define CAT_BUFFER 4096 /* size of the read buffer */
/* END CAT SETTINGS */

#define COND_PERROR_EXP(condition, function_name, expression)                  \
  if (condition) {                                                             \
    perror(function_name);                                                     \
    expression;                                                                \
  }

int minibox_main(int argc, char **argv);
int ascii_main(int argc, char **argv);
int echo_main(int argc, char **argv);
int yes_main(int argc, char **argv);
int cat_main(int argc, char **argv);
int pwd_main(int argc, char **argv);
int wc_main(int argc, char **argv);
int ls_main(int argc, char **argv);
int sh_main(int argc, char **argv);
int sha1sum_main(int argc, char **argv);
int true_main(int argc, char **argv);
int false_main(int argc, char **argv);
int sync_main(int argc, char **argv);
int head_main(int argc, char **argv);
int clear_main(int argc, char **argv);
int top_main(int argc, char **argv);
int ps_main(int argc, char **argv);
int dmesg_main(int argc, char **argv);
int mv_main(int argc, char **argv);
