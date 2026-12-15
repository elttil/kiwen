// SPDX-License-Identifier: 0BSD
// Copyright (C) 2023-2026 Anton Kling <anton@kling.gg>
#include "ast.h"
#include "complete.h"
#include "lexer.h"
#include <errno.h>
#include <error.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <tb/sb.h>
#include <tb/sv.h>
#include <termios.h>
#include <unistd.h>

#ifdef USE_ARENA
#define ARENA_IMPLEMENTATION
#define ARENA_MALLOC_REPLACE_CTX actx
#include "arena.h"
#endif // USE_ARENA

int active_processes = 0;

int execute_command(struct AST *ast, int input_fd);

#define SH_MAX_STAGES 8

static bool interactive = false;
// The terminal's mode for the programs sh runs; sh edits a line in its own.
static bool have_terminal = false;
static struct termios job_mode;

static volatile sig_atomic_t in_foreground = 0;
static volatile sig_atomic_t interrupted = 0;

// The job is in sh's process group, so it got the SIGINT too.
static void note_interrupt(int signo) {
  (void)signo;
  if (in_foreground) {
    interrupted = 1;
  }
}

static void foreground_end(void) {
  in_foreground = 0;
  if (!interrupted) {
    return;
  }
  interrupted = 0;
  if (!interactive) {
    exit(128 + SIGINT);
  }
  putchar('\n');
  fflush(stdout);
}

// In a child, before exec.
static void foreground_leave(void) {
  signal(SIGINT, SIG_DFL);
}

// Builds argv for one stage; caller frees each entry up to *out_argc.
static void build_argv(struct AST *ast, char **argv, int *out_argc) {
  argv[0] = SV_TO_C(ast->val.string);
  int i = 1;
  for (struct AST *child = ast->children; child; i++, child = child->next) {
    argv[i] = SV_TO_C(child->val.string);
  }
  argv[i] = NULL;
  *out_argc = i;
}

static void free_argv(char **argv, int argc) {
  for (int j = 0; j < argc; j++) {
    free(argv[j]);
  }
}

// In the child, after the pipe dup2()s: an explicit redirection wins over the
// pipe, and a failure exits.
static void apply_file_out(struct AST *ast) {
  if (sv_isempty(ast->file_out)) {
    return;
  }
  char *path = SV_TO_C(ast->file_out);
  int fd = open(
      path, O_WRONLY | O_CREAT | ((ast->file_out_append) ? O_APPEND : O_TRUNC),
      0666);
  if (-1 == fd) {
    fprintf(stderr, "sh: %s: %s\n", path, strerror(errno));
    exit(1);
  }
  free(path);
  dup2(fd, ast->file_out_fd_to_use);
  close(fd);
}

static int execute_pipeline(struct AST *ast) {
  struct AST *stage[SH_MAX_STAGES];
  int nstages = 0;
  for (struct AST *s = ast; s; s = s->pipe_rhs) {
    if (SH_MAX_STAGES == nstages) {
      fprintf(stderr, "sh: pipeline longer than %d stages\n", SH_MAX_STAGES);
      return 1;
    }
    stage[nstages++] = s;
  }
  const int npipes = nstages - 1;

  // Pipe j joins stage j's stdout to stage j+1's stdin.
  int ends[SH_MAX_STAGES - 1][2];
  int made = 0;
  for (; made < npipes; made++) {
    if (-1 == pipe(ends[made])) {
      perror("sh: pipe");
      break;
    }
  }
  if (made != npipes) {
    for (int j = 0; j < made; j++) {
      close(ends[j][0]);
      close(ends[j][1]);
    }
    return 1;
  }

  pid_t pids[SH_MAX_STAGES];
  int started = 0;
  for (int i = 0; i < nstages; i++) {
    char *argv[100];
    int argc;
    build_argv(stage[i], argv, &argc);

    pid_t pid = fork();
    if (-1 == pid) {
      perror("sh: fork");
      free_argv(argv, argc);
      break;
    }
    if (0 == pid) {
      foreground_leave();
      if (i > 0) {
        dup2(ends[i - 1][0], STDIN_FILENO);
      }
      if (i < npipes) {
        dup2(ends[i][1], STDOUT_FILENO);
      }
      // A stray write end keeps the pipe open, and the reader never sees EOF.
      for (int j = 0; j < npipes; j++) {
        close(ends[j][0]);
        close(ends[j][1]);
      }
      apply_file_out(stage[i]);

      execvp(argv[0], argv);
      perror("execvp");
      exit(1);
    }

    pids[started++] = pid;
    in_foreground = 1;
    free_argv(argv, argc);
  }

  for (int j = 0; j < npipes; j++) {
    close(ends[j][0]);
    close(ends[j][1]);
  }

  int rc = 0;
  for (int reaped = 0; reaped < started; reaped++) {
    int status;
    pid_t pid = wait(&status);
    if (-1 == pid) {
      break;
    }
    if (started > 0 && pid == pids[started - 1]) {
      rc = WEXITSTATUS(status); // the pipeline's status is its last stage's
    }
  }
  foreground_end();
  return rc;
}

int execute_binary(struct AST *ast, int input_fd) {
  char *program = SV_TO_C(ast->val.string);
  struct AST *child = ast->children;
  char *argv[100];
  argv[0] = program;
  int i = 1;
  for (; child; i++, child = child->next) {
    argv[i] = SV_TO_C(child->val.string);
  }
  argv[i] = NULL;

  int in = input_fd;
  int out = STDOUT_FILENO;

  int pid = fork();
  if (-1 == pid) {
    perror("sh: fork");
    for (int j = 0; j < i; j++) {
      free(argv[j]);
    }
    return 1;
  }
  if (0 == pid) {
    foreground_leave();
    // Out of the terminal's group, so Ctrl-C leaves it running.
    if (ast->should_background && -1 == setsid()) {
      perror("sh: setsid");
    }
    if (in != STDIN_FILENO) {
      dup2(in, STDIN_FILENO);
      close(in);
    }
    if (out != STDOUT_FILENO) {
      dup2(out, STDOUT_FILENO);
      close(out);
    }
    apply_file_out(ast);

    execvp(program, argv);
    perror("execvp");
    exit(1);
  }

  for (int j = 0; j < i; j++) {
    free(argv[j]);
  }

  active_processes++;
  if (ast->should_background) {
    return pid;
  }
  in_foreground = 1;

  int rc = 0;
  // FIXME: Should use waitpid
  for (; active_processes > 0;) {
    int status;
    if (-1 == wait(&status)) {
      continue;
    }
    rc = WEXITSTATUS(status);
    active_processes--;
  }
  foreground_end();
  return rc;
}

int execute_command(struct AST *ast, int input_fd) {
  struct sv program = ast->val.string;
  if (sv_eq(program, C_TO_SV("cd"))) {
    struct AST *child = ast->children;
    const char *home = getenv("HOME");
    char *dir = child ? SV_TO_C(child->val.string) : NULL;
    int rc = chdir(dir ? dir : (home && *home ? home : "/"));
    free(dir);
    if (-1 == rc) {
      perror("cd");
      return 1;
    }
    return 0;
  } else if (sv_eq(program, C_TO_SV("exit"))) {
    uint64_t rc = 0;
    struct AST *child = ast->children;
    if (child) {
      struct sv rest;
      rc = sv_parse_unsigned_number(child->val.string, &rest, NULL);
      if (rc > 255) {
        rc = 2;
      }
      if (!sv_isempty(rest)) {
        rc = 2;
      }
    }
    exit(rc);
    sa_assert_check(0);
    return 0;
  }
  if (ast->pipe_rhs) {
    return execute_pipeline(ast);
  }
  return execute_binary(ast, input_fd);
}

void set_env_from_ast(struct AST *ast) {
  sa_assert_check(AST_VALUE_STRING == ast->val.type);
  char *name = SV_TO_C(ast->val.string);

  struct AST *child = ast->children;
  sa_assert_check(AST_VALUE_STRING == child->val.type);
  char *value = SV_TO_C(child->val.string);

  setenv(name, value, 1);

  free(value);
  free(name);
}

int execute_ast(struct AST *ast) {
  int rc = -1;
  for (; ast;) {
    if (AST_SET == ast->type) {
      set_env_from_ast(ast);
    } else if (AST_COMMAND == ast->type) {
      rc = execute_command(ast, STDIN_FILENO);
    } else if (AST_CONDITIONAL_AND == ast->type) {
      if (0 != rc) {
        ast = ast->next;
        if (!ast) {
          break;
        }
      }
    } else if (AST_CONDITIONAL_NOT == ast->type) {
      if (0 == rc) {
        ast = ast->next;
        if (!ast) {
          break;
        }
      }
    }
    ast = ast->next;
  }
  return rc < 0 ? 0 : rc;
}

// The exit status of the last line run, shown by the prompt.
static int last_status;

static void print_prompt(void) {
  char buffer[256];
  // The directory in yellow, then a dim '>'. After a failed line the '>' is
  // red and its exit status comes before it. A theme's palette decides what
  // those colours are.
  // No trailing newline, so line buffering would withhold it.
  if (0 == last_status) {
    printf("\033[33m%s\033[0m \033[90m>\033[0m ", getcwd(buffer, 256));
  } else {
    printf("\033[33m%s\033[0m \033[31m%d >\033[0m ", getcwd(buffer, 256),
           last_status);
  }
  fflush(stdout);
}

static bool read_line(struct sb *s) {
  int rc;
  bool last_was_tab = false;
  for (;;) {
    char c;
    rc = read(0, &c, 1);
    if (0 == rc) {
      return false;
    }
    // The terminal holds a read until a key arrives: a wait that timed out,
    // or was displaced by another reader, means nothing typed yet.
    if (0 > rc && (ETIMEDOUT == errno || EAGAIN == errno)) {
      continue;
    }
    if (0 > rc) {
      perror("read");
      msleep(10);
      continue;
    }
    if ('\t' == c) {
      if (complete_line(s, last_was_tab)) {
        print_prompt();
        fwrite(s->string, 1, s->length, stdout);
      }
      fflush(stdout);
      last_was_tab = true;
      continue;
    }
    last_was_tab = false;
    // stdout is line buffered: without a flush the echo waits for Enter.
    if ('\b' == c) {
      if (sb_delete_right(s, 1) > 0) {
        fputs("\b \b", stdout);
        fflush(stdout);
      }
      continue;
    }
    if (0x03 == c) { // Ctrl-C
      fputs("^C\n", stdout);
      sb_reset(s);
      print_prompt();
      continue;
    }
    if ('\f' == c) { // Ctrl-L
      fputs("\033[2J\033[H", stdout);
      print_prompt();
      fwrite(s->string, 1, s->length, stdout);
      fflush(stdout);
      continue;
    }
    if (0x04 == c && 0 == s->length) { // Ctrl-D
      putchar('\n');
      fflush(stdout);
      return false;
    }
    // Echoed, a control byte could start an escape sequence in the terminal.
    if ((unsigned char)c < ' ' && '\n' != c) {
      continue;
    }
    sb_append_char(s, c);
    putchar(c);
    fflush(stdout);
    if ('\n' == c) {
      return true;
    }
  }
}

// False at end of input, or on Ctrl-D at an empty line.
bool get_line(struct sb *s) {
  if (!have_terminal) {
    return read_line(s);
  }
  struct termios editing = job_mode;
  editing.c_lflag &= ~(ICANON | ISIG);
  (void)tcsetattr(STDIN_FILENO, TCSANOW, &editing);
  bool got = read_line(s);
  (void)tcsetattr(STDIN_FILENO, TCSANOW, &job_mode);
  return got;
}

// The status of the last command, or 2 if `text` does not parse.
static int run_text(struct sv text) {
  struct TOKEN *h = NULL;
  struct AST *ast_h = NULL;
  int rc = 2;
  if (lex(text, &h) && generate_ast(h, &ast_h)) {
    rc = execute_ast(ast_h);
  }
  free_tokens(h);
  free_ast(ast_h);
  return rc;
}

int source_file(const char *path) {
  int fd = open(path, O_RDONLY, 0);
  if (-1 == fd) {
    return 0;
  }
  char buffer[8192];
  struct sb file;
  sb_init(&file);

  if (-1 == sb_read_all(&file, fd)) {
    close(fd);
    return 0;
  }

  close(fd);
  struct TOKEN *h = NULL;
  struct AST *ast_h = NULL;
  bool parsed = lex(SB_TO_SV(file), &h) && generate_ast(h, &ast_h);
  if (parsed) {
    execute_ast(ast_h);
  }
  free_tokens(h);
  free_ast(ast_h);
  sb_free(&file);
  return parsed;
}

int sh_main(int argc, char **argv) {
  // execvp() fails every bare command name if PATH is unset. Set before
  // /profile so /profile can override it.
  if (!getenv("PATH")) {
    setenv("PATH", "/bin", 1);
  }
  // cd already treats an unset HOME as /.
  if (!getenv("HOME")) {
    setenv("HOME", "/", 1);
  }
  signal(SIGINT, note_interrupt);
  // The terminal speaks xterm, as does the far end of an ssh session.
  if (!getenv("TERM")) {
    setenv("TERM", "xterm", 1);
  }
  (void)source_file("/profile");
  if (argc > 2 && 0 == strcmp(argv[1], "-c")) {
    return run_text(C_TO_SV(argv[2]));
  }
  if (argc > 1) {
    return source_file(argv[1]) ? 0 : 1;
  }
  interactive = true;
  have_terminal = 0 == tcgetattr(STDIN_FILENO, &job_mode);

  for (;;) {
    print_prompt();
    struct sb line;
    sb_init(&line);
    if (!get_line(&line)) {
      exit(0);
    }
    {
      struct TOKEN *h = NULL;
      struct AST *ast_h = NULL;
      if (lex(SB_TO_SV(line), &h) && generate_ast(h, &ast_h)) {
        last_status = execute_ast(ast_h);
      }
#ifdef USE_ARENA
      arena_free(&ARENA_MALLOC_REPLACE_CTX);
#else  // USE_ARENA
      free_tokens(h);
      free_ast(ast_h);
#endif // USE_ARENA
    }
    sb_free(&line);
  }
  return 0;
}
