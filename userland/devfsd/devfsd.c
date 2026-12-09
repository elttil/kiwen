// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <errno.h>
#include <fcntl.h>
#include <log.h>
#include <mount_table.h>
#include <stdlib.h>
#include <string.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../libfsserver/fsserver.h"

#define LOG(fmt, ...) logmsg("devfsd", fmt, ##__VA_ARGS__)

// A connection's ctx_type. The attach channel has none, which reads as 0.
enum node {
  NODE_DIR = 0,
  NODE_NULL,
  NODE_ZERO,
  NODE_RANDOM,
  NODE_URANDOM,
};

static const struct {
  const char *name;
  enum node node;
} devices[] = {
    {"null", NODE_NULL},
    {"zero", NODE_ZERO},
    {"random", NODE_RANDOM},
    {"urandom", NODE_URANDOM},
};

#define DEVICE_COUNT (sizeof(devices) / sizeof(devices[0]))

static enum node current_node(void) {
  int type;
  (void)fs_server_current_ctx(&type);
  return (enum node)type;
}

static err_t devfsd_open(int connection, const char *path, int flags,
                         int *out_client, int *out_server, u64 request_id,
                         int reply) {
  (void)connection;
  (void)request_id;
  (void)reply;
  size_t len = strlen(path);
  bool wants_dir = len > 0 && '/' == path[len - 1];
  if (wants_dir) {
    len--;
  }
  int node = 0 == len ? NODE_DIR : -1;
  for (size_t i = 0; i < DEVICE_COUNT && -1 == node; i++) {
    if (len == strlen(devices[i].name) &&
        0 == strncmp(path, devices[i].name, len)) {
      node = devices[i].node;
    }
  }
  if (-1 == node) {
    return ERROR_NO_FILE;
  }
  if (wants_dir && NODE_DIR != node) {
    return ERROR_NOT_A_DIRECTORY;
  }

  int offered = fs_server_take_offered();
  if (-1 == offered) {
    return ERROR_INVALID_ARGUMENT;
  }
  if (!fs_server_add_client_ctx(offered, flags, NULL, node)) {
    close(offered);
    return ERROR_NO_MEMORY;
  }
  *out_client = -1;
  *out_server = offered;
  return ERROR_SUCCESS;
}

static err_t devfsd_read(int connection, void *buf, size_t count,
                         size_t offset, size_t *out_len, u64 request_id,
                         int reply) {
  (void)connection;
  (void)offset;
  (void)request_id;
  (void)reply;
  switch (current_node()) {
  case NODE_DIR:
    return ERROR_IS_A_DIRECTORY;
  case NODE_NULL:
    *out_len = 0;
    return ERROR_SUCCESS;
  case NODE_ZERO:
    memset(buf, 0, count);
    *out_len = count;
    return ERROR_SUCCESS;
  case NODE_RANDOM:
  case NODE_URANDOM:
    randomfill(buf, (uint32_t)count);
    *out_len = count;
    return ERROR_SUCCESS;
  }
  return ERROR_INVALID_ARGUMENT;
}

static err_t devfsd_write(int connection, const void *buf, size_t count,
                          size_t offset, size_t *out_len, u64 request_id,
                          int reply) {
  (void)connection;
  (void)buf;
  (void)offset;
  (void)request_id;
  (void)reply;
  if (NODE_DIR == current_node()) {
    return ERROR_IS_A_DIRECTORY;
  }
  *out_len = count;
  return ERROR_SUCCESS;
}

static void devfsd_close(int connection) {
  close(connection);
}

static err_t devfsd_getdent(int connection, u64 cookie,
                            struct fs_dirents *out) {
  (void)connection;
  if (NODE_DIR != current_node()) {
    return ERROR_NOT_A_DIRECTORY;
  }
  u64 i = cookie;
  for (; i < DEVICE_COUNT; i++) {
    const char *name = devices[i].name;
    if (!fs_dirents_put(out, i + 1, (u32)devices[i].node + 1, name,
                        strlen(name))) {
      break;
    }
  }
  return i == cookie ? ERROR_END_OF_DIRECTORY : ERROR_SUCCESS;
}

static err_t devfsd_stat(int connection, struct stat *out) {
  (void)connection;
  enum node node = current_node();
  memset(out, 0, sizeof(*out));
  out->st_ino = (ino_t)node + 1;
  out->st_nlink = 1;
  out->st_mode = NODE_DIR == node ? (S_IFDIR | 0755) : (S_IFCHR | 0666);
  return ERROR_SUCCESS;
}

static const struct fs_server_ops devfsd_ops = {
    .open = devfsd_open,
    .read = devfsd_read,
    .write = devfsd_write,
    .close = devfsd_close,
    .getdent = devfsd_getdent,
    .stat = devfsd_stat,
};

int main(int argc, char **argv) {
  if (argc < 2) {
    LOG("usage: devfsd <serve-path>\n");
    return 1;
  }
  int reader;
  if (-1 == mount_table_resolve(argv[1], &reader, NULL)) {
    LOG("'%s' not in our mount table\n", argv[1]);
    return 1;
  }


  fs_server_set_offsets(FS_SERVER_OFFSETS_SEEKABLE);
  fs_server_set_default_ready(FS_POLL_IN | FS_POLL_OUT);
  int channels[] = {reader};
  fs_server_run(channels, 1, &devfsd_ops, NULL);
}
