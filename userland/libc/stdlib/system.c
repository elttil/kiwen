// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <stdlib.h>
#include <sys/wait.h>
#include <unistd.h>

#include <fcntl.h>
#include <stdio.h>

int system(const char *command) {
  if (!command) {
    return -1;
  }
   int sfd = open("/dev/serial", O_WRITE);
   dprintf(sfd, "command: %s\n", command);
   close(sfd);
  pid_t pid = fork();
  if (-1 == pid) {
    return -1;
  }
  if (0 == pid) {
    char *argv[] = {"sh", "-c", (char *)command, NULL};
    execv("/bin/sh", argv);
    _exit(127);
  }
  int status;
  if (-1 == waitpid(pid, &status, 0)) {
    return -1;
  }
  return status;
}
