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
  NODE_SERIAL,
};

static const struct {
  const char *name;
  enum node node;
} devices[] = {
    {"null", NODE_NULL},       {"zero", NODE_ZERO},     {"random", NODE_RANDOM},
    {"urandom", NODE_URANDOM}, {"serial", NODE_SERIAL},
};

#define DEVICE_COUNT (sizeof(devices) / sizeof(devices[0]))

static enum node current_node(void) {
  int type;
  (void)fs_server_current_ctx(&type);
  return (enum node)type;
}

// The device `path` names, -1 for none.
static int path_node(const char *path, size_t len) {
  if (0 == len) {
    return NODE_DIR;
  }
  for (size_t i = 0; i < DEVICE_COUNT; i++) {
    if (len == strlen(devices[i].name) &&
        0 == strncmp(path, devices[i].name, len)) {
      return devices[i].node;
    }
  }
  return -1;
}

static err_t devfsd_open(struct fs_server_request *r) {
  size_t len = strlen(r->path);
  bool wants_dir = len > 0 && '/' == r->path[len - 1];
  if (wants_dir) {
    len--;
  }
  int node = path_node(r->path, len);
  if (-1 == node) {
    return ERROR_NO_FILE;
  }
  if (wants_dir && NODE_DIR != node) {
    return ERROR_NOT_A_DIRECTORY;
  }
  if (-1 == r->offered) {
    return ERROR_INVALID_ARGUMENT;
  }
  // Left in r->offered on failure, which closes it.
  if (!fs_server_add_client_ctx(r->offered, r->flags, NULL, node)) {
    return ERROR_NO_MEMORY;
  }
  r->server = r->offered;
  r->offered = -1;
  return ERROR_SUCCESS;
}

static err_t devfsd_read(struct fs_server_request *r) {
  switch (current_node()) {
  case NODE_DIR:
    return ERROR_IS_A_DIRECTORY;
  case NODE_NULL:
    return ERROR_SUCCESS;
  case NODE_SERIAL:
    return ERROR_SUCCESS;
  case NODE_ZERO:
    memset(r->buf, 0, r->count);
    r->length = r->count;
    return ERROR_SUCCESS;
  case NODE_RANDOM:
  case NODE_URANDOM:
    randomfill(r->buf, (uint32_t)r->count);
    r->length = r->count;
    return ERROR_SUCCESS;
  }
  return ERROR_INVALID_ARGUMENT;
}

static err_t devfsd_write(struct fs_server_request *r) {
  if (NODE_DIR == current_node()) {
    return ERROR_IS_A_DIRECTORY;
  }
  if (NODE_SERIAL == current_node()) {
    write(1, r->buf, r->count);
  }
  r->length = r->count;
  return ERROR_SUCCESS;
}

static void devfsd_close(int connection) {
  close(connection);
}

static err_t devfsd_getdent(struct fs_server_request *r) {
  struct fs_dirents out = {r->buf, r->count, 0};
  if (NODE_DIR != current_node()) {
    return ERROR_NOT_A_DIRECTORY;
  }
  u64 i = r->offset;
  for (; i < DEVICE_COUNT; i++) {
    const char *name = devices[i].name;
    if (!fs_dirents_put(&out, i + 1, (u32)devices[i].node + 1, name,
                        strlen(name))) {
      break;
    }
  }
  if (i == r->offset) {
    return ERROR_END_OF_DIRECTORY;
  }
  r->length = out.used;
  return ERROR_SUCCESS;
}

static err_t devfsd_stat(struct fs_server_request *r) {
  enum node node = current_node();
  memset(&r->stat, 0, sizeof(r->stat));
  r->stat.st_ino = (ino_t)node + 1;
  r->stat.st_nlink = 1;
  r->stat.st_mode = NODE_DIR == node ? (S_IFDIR | 0755) : (S_IFCHR | 0666);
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
