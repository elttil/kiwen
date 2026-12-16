// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
#ifndef UNISTD_H
#define UNISTD_H
#ifdef __cplusplus
extern "C" {
#endif
#include <errno.h>
#include <mount_table.h>
#include <sandbox.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/types.h>
#include <syscalls.h>
struct sv;

#define RC_ERROR_TO_ERRNO(expr)                                                \
  {                                                                            \
    int rc_errno = error_to_errno(expr);                                       \
    if (rc_errno > 0) {                                                        \
      errno = rc_errno;                                                        \
      return -1;                                                               \
    }                                                                          \
    return 0;                                                                  \
  }

#define STDIN_FILENO 0
#define STDOUT_FILENO 1
#define STDERR_FILENO 2

#define _POSIX_THREAD_ATTR_STACKSIZE 200809L
#define _POSIX_VDISABLE '\0'

extern int opterr, optind, optopt;
extern char *optarg;

ssize_t read(int fd, void *buf, size_t count);
ssize_t write(int fd, const void *buf, size_t count);
off_t lseek(int fd, off_t offset, int whence);

pid_t fork(void);
// Charges the child's memory to the allocator sa_default_allocator()
// names; sa_fork_from() takes one explicitly.
err_t sa_fork(pid_t *pid);
err_t sa_fork_from(int allocator, pid_t *pid);

// fork(), plus an od naming the child: the only thing waitod() and
// process_kill() accept. The child gets -1. Close it after waitod() reaps.
pid_t fork_handle(int *out_child);
err_t sa_fork_handle(pid_t *pid, int *out_child);
err_t sa_fork_handle_from(int allocator, pid_t *pid, int *out_child);

// Returns at once; the child dies at its next syscall return, so waitod()
// tells when it is gone. Succeeds if it already is.
int process_kill(int process);
err_t sa_process_kill(int process);

int close(int fd);
int unlink(const char *path);
int rmdir(const char *path);

err_t sa_close(int od);

int execvp(const char *file, char *const argv[]);
int execv(const char *pathname, char *const argv[]);
int execve(const char *pathname, char *const argv[], char *const envp[]);
int pause(void);
#define GETENTROPY_MAX 256
int getentropy(void *buffer, size_t length);

// The pid `process` names, or this process's own for OD_SELF.
err_t sa_process_pid(int process, u64 *out_pid);
err_t sa_process_parent_pid(u64 *out_pid);
err_t sa_core_count(u64 *out);
// What fault reports and process listings call this process.
err_t sa_process_set_name(const char *name, u64 length);
err_t sa_process_set_name_from(int allocator, const char *name, u64 length);
#define _SC_ARG_MAX 0
#define _SC_CHILD_MAX 1
#define _SC_CLK_TCK 2
#define _SC_OPEN_MAX 4
#define _SC_VERSION 29
#define _SC_PAGESIZE 30
#define _SC_PAGE_SIZE _SC_PAGESIZE
#define _SC_LINE_MAX 43
#define _SC_TTY_NAME_MAX 72
#define _SC_LOGIN_NAME_MAX 71
#define _SC_NPROCESSORS_CONF 83
#define _SC_NPROCESSORS_ONLN 84
#define _SC_PHYS_PAGES 85
#define _SC_AVPHYS_PAGES 86
#define _SC_SYMLOOP_MAX 173
#define _SC_HOST_NAME_MAX 180
long sysconf(int name);

#define _CS_PATH 0
size_t confstr(int name, char *buf, size_t len);

#define F_OK 0
#define R_OK 4
#define W_OK 2
#define X_OK 1

extern char **environ;
pid_t getpid(void);
pid_t getppid(void);
uid_t getuid(void);
uid_t geteuid(void);
gid_t getgid(void);
gid_t getegid(void);
// Succeed only for the one user and group, 0.
int setuid(uid_t uid);
int seteuid(uid_t uid);
int setgid(gid_t gid);
int setegid(gid_t gid);
int getgroups(int size, gid_t list[]);
char *getlogin(void);
char *ttyname(int fd);
// The value is only remembered; the scheduler has no priorities.
int nice(int incr);

// A process group has no number, so every pgid and sid is a pid. Making a
// process its own group leader takes it out of its group.
pid_t getpgrp(void);
pid_t getpgid(pid_t pid);
int setpgid(pid_t pid, pid_t pgid);
pid_t getsid(pid_t pid);
pid_t setsid(void);
// Exits without running atexit() handlers or flushing stdio.
void _exit(int status) __attribute__((noreturn));
int access(const char *path, int mode);
int isatty(int fd);
ssize_t readlink(const char *path, char *buf, size_t bufsize);
int link(const char *existing, const char *new_path);
int symlink(const char *target, const char *link_path);
int gethostname(char *name, size_t len);

// Backed by $PWD so a child inherits the cwd across exec.
int chdir(const char *path);
char *getcwd(char *buf, size_t size);

int getopt(int argc, char *const *argv, const char *optstring);

void msleep(u64 ms);
int usleep(unsigned int useconds);
unsigned int sleep(unsigned int seconds);
int ftruncate(int fd, off_t length);

// Flushes caches held by the servers this process talks to. sync()
// reaches every connection in the mount table; fsync() just the one
// behind `fd`, and unlike sync() it can report a failure.
void sync(void);
int fsync(int fd);

// Both charge sa_default_allocator() if the od table has to grow.
err_t sa_dup2(int old_od, int new_od);
int dup2(int oldfd, int newfd);
err_t sa_dup(int od, int offset, int *out_od);
int dup(int fd);

ssize_t pwrite(int fd, const void *buf, size_t count, off_t offset);
ssize_t pread(int fd, void *buf, size_t count, off_t offset);

err_t sa_recvfd(int od, int *out_od);
int recvfd(int fd);

err_t sa_sendfd(int od, int inc_od);
int sendfd(int fd, int inc_fd);

// One-directional: ipc_send() on *out_writer, ipc_recv() on *out_reader.
// sa_channel_from() charges `allocator`.
int channel(int *out_reader, int *out_writer);
err_t sa_channel(int *out_reader, int *out_writer);
err_t sa_channel_from(int allocator, int *out_reader, int *out_writer);

// fd[0] is the read end, fd[1] the write end, both served by piped. The pipe
// is charged to an allocator minted from `allocator`, returned when both
// ends are closed. ERROR_NO_FILE without PIPE_SERVICE_PATH in the mount table.
int pipe(int fd[2]);
err_t sa_pipe_from(int allocator, int fd[2]);

// `timeout` is in ms, or TIMEOUT_IPC_DEFAULT for the object's configured
// one. At most IPC_MAX_ODS ods per message. `out` may be NULL.
err_t sa_ipc_send(int od, const void *buf, u64 length, const int *ods,
                  u64 od_count, u64 *out, u64 timeout);
ssize_t ipc_send(int od, const void *buf, size_t length, const int *ods,
                 size_t od_count, u64 timeout);

// Installs the first `od_capacity` attached ods into `ods` and closes the
// rest. *out_od_count is how many were attached, which can exceed the
// capacity; it may be NULL. ipc_recv() returns 0 at EOF. Room for the ods
// is charged to sa_default_allocator().
err_t sa_ipc_recv(int od, void *buf, u64 length, u64 *out_len, int *ods,
                  u64 od_capacity, u64 *out_od_count, u64 timeout);
ssize_t ipc_recv(int od, void *buf, size_t length, int *ods, size_t od_capacity,
                 size_t *out_od_count, u64 timeout);

// ipc_send() with a new channel's writer as ods[0], ahead of `ods`; its
// reader comes back in *out_reply. On failure neither end is left open.
// sa_ipc_call_from() charges the channel to `allocator`.
err_t sa_ipc_call(int od, const void *buf, u64 length, const int *ods,
                  u64 od_count, int *out_reply, u64 timeout);
err_t sa_ipc_call_from(int allocator, int od, const void *buf, u64 length,
                       const int *ods, u64 od_count, int *out_reply,
                       u64 timeout);
int ipc_call(int od, const void *buf, size_t length, const int *ods,
             size_t od_count, u64 timeout);

// Execs an ELF image in ordinary caller memory. `mounts` is a
// mount_table_serialize() blob carried like argv/envp; NULL/0 for none.
err_t sa_exec_mem(const void *addr, size_t length, struct sv *args,
                  u32 number_of_args, struct sv *envs, u32 number_of_envs,
                  const void *mounts, u64 mounts_length);
int exec_mem(const void *addr, size_t length, char *const argv[]);

// Charges the new image's segments, its stack and the copy it is loaded
// from to `allocator`.
err_t sa_exec_mem_from(int allocator, const void *addr, size_t length,
                       struct sv *args, u32 number_of_args, struct sv *envs,
                       u32 number_of_envs, const void *mounts,
                       u64 mounts_length);
// From a shared-memory object instead of memory. `shm` is consumed, success or
// failure: never close it afterward.
err_t sa_exec_shm_from(int allocator, int shm, size_t length, struct sv *args,
                       u32 number_of_args, struct sv *envs, u32 number_of_envs,
                       const void *mounts, u64 mounts_length);
err_t sa_exec_shm(int shm, size_t length, struct sv *args, u32 number_of_args,
                  struct sv *envs, u32 number_of_envs, const void *mounts,
                  u64 mounts_length);
// The same with the caller's environment and mount table. `shm` is consumed
// here too, whatever fails.
int exec_mem_from_shm(int shm, size_t length, char *const argv[]);

// Closes every od except those in `keep`.
err_t sa_close_all_except(const int *keep, u64 count);
int close_all_except(const int *keep, size_t count);

// exec_mem() with `sandbox`'s mount table. With strip_other_ods set it
// first closes every od not kept, and fails rather than exec unstripped.
int exec_mem_sandboxed(const void *addr, size_t length, char *const argv[],
                       const struct sandbox *sandbox);
// From a shared-memory object; `shm` survives the strip whether `sandbox` keeps
// it or not, and is consumed, success or failure.
int exec_mem_sandboxed_from_shm(int shm, size_t length, char *const argv[],
                                const struct sandbox *sandbox);

// Execs whatever read_whole_file() produced: `shm` if it is not -1, else
// addr/size.
int exec_mem_from_fetch(void *addr, size_t size, int shm, char *const argv[]);
int exec_mem_sandboxed_from_fetch(void *addr, size_t size, int shm,
                                  char *const argv[],
                                  const struct sandbox *sandbox);

// Fetches through the caller's namespace, then execs with `sandbox`'s.
int execv_sandboxed(const char *pathname, char *const argv[],
                    const struct sandbox *sandbox);

// The fetch half of execv(), for a caller that drops capabilities between
// fetch and exec. Either *out_shm is a shared-memory od and *out_addr is unset,
// or *out_shm is -1 and *out_addr/*out_size are a malloc()'d copy.
int read_whole_file(const char *path, void **out_addr, size_t *out_size,
                    int *out_shm);

// Only after a failed *_from_fetch() exec, which consumed any `shm`. A
// `shm` never handed to an exec still needs close().
void read_whole_file_free(void *addr, int shm);

__attribute__((noreturn)) void _exit(int status);

#ifdef __cplusplus
}
#endif
#endif
