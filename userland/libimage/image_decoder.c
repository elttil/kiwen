// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include "image_decoder.h"

#include <errno.h>
#include <fcntl.h>
#include <sandbox.h>
#include <stdlib.h>
#include <string.h>
#include <sys/imageproto.h>
#include <sys/mman.h>
#include <sys/shm.h>
#include <sys/wait.h>
#include <syscalls.h>
#include <unistd.h>

#define IMAGE_DECODER_PATH "/bin/imagedec"

err_t image_decoder_spawn(struct image_decoder *decoder, int allocator,
                          u32 flags) {
  decoder->requests = -1;
  decoder->process = -1;

  err_t e;
  int reader, writer;
  if (ERROR_SUCCESS != (e = sa_channel(&reader, &writer))) {
    return e;
  }
  pid_t pid;
  int process = -1;
  if (ERROR_SUCCESS != (e = sa_fork_handle_from(allocator, &pid, &process))) {
    close(reader);
    close(writer);
    return e;
  }
  if (0 == pid) {
    struct sandbox sandbox;
    sandbox_init(&sandbox);
    if (-1 == sandbox_add_mount(&sandbox, "/mem/self", allocator, O_RDWR) ||
        -1 == sandbox_add_mount(&sandbox, "requests", reader, O_RDWR)) {
      exit(1);
    }
    char *args[] = {"imagedec", "requests",
                    (flags & IMAGE_DECODER_NO_FORK) ? "nofork" : NULL, NULL};
    execv_sandboxed(IMAGE_DECODER_PATH, args, &sandbox);
    exit(1);
  }
  close(reader);
  decoder->requests = writer;
  decoder->process = process;
  return ERROR_SUCCESS;
}

void image_decoder_close(struct image_decoder *decoder) {
  if (-1 != decoder->requests) {
    close(decoder->requests);
    decoder->requests = -1;
  }
  if (-1 != decoder->process) {
    UNUSED(sa_process_kill(decoder->process));
    UNUSED(waitod(decoder->process, NULL, NULL));
    close(decoder->process);
    decoder->process = -1;
  }
}

err_t image_decoder_submit(struct image_decoder *decoder, int file_shm,
                           u64 file_length, u32 max_width, u32 max_height,
                           int out_shm, u64 out_length, struct image_job *job) {
  job->reply = -1;
  struct image_request req = {
      .file_length = file_length,
      .out_length = out_length,
      .max_width = max_width,
      .max_height = max_height,
  };
  int ods[] = {file_shm, out_shm};
  TRY(sa_ipc_call(decoder->requests, &req, sizeof(req), ods, 2, &job->reply,
                  TIMEOUT_IPC_FOREVER));
  job->out_length = out_length;
  job->max_width = max_width;
  job->max_height = max_height;
  return ERROR_SUCCESS;
}

// The decoder parses untrusted input, so its reply is not trusted either.
static bool reply_fits(const struct image_job *job,
                       const struct image_reply *r) {
  if (0 == r->width || 0 == r->height || r->stride / 4 < r->width) {
    return false;
  }
  if ((0 != job->max_width && r->width > job->max_width) ||
      (0 != job->max_height && r->height > job->max_height)) {
    return false;
  }
  return (u64)r->stride * r->height <= job->out_length;
}

err_t image_decoder_result(struct image_job *job, bool block,
                           struct image_info *out) {
  struct image_reply r;
  u64 len = 0;
  err_t e = sa_ipc_recv(job->reply, &r, sizeof(r), &len, NULL, 0, NULL,
                        block ? TIMEOUT_IPC_FOREVER : 0);
  if (ERROR_READ_WOULD_BLOCK == e) {
    return e;
  }
  image_decoder_cancel(job);
  if (ERROR_SUCCESS != e) {
    return e;
  }
  if (sizeof(r) != len) {
    return ERROR_INVALID_FORMAT;
  }
  if (ERROR_SUCCESS != r.status) {
    return (err_t)r.status;
  }
  if (!reply_fits(job, &r)) {
    return ERROR_INVALID_FORMAT;
  }
  out->width = r.width;
  out->height = r.height;
  out->stride = r.stride;
  out->source_width = r.source_width;
  out->source_height = r.source_height;
  return ERROR_SUCCESS;
}

void image_decoder_cancel(struct image_job *job) {
  if (-1 != job->reply) {
    close(job->reply);
    job->reply = -1;
  }
}

err_t image_decoder_decode(struct image_decoder *decoder, int file_shm,
                           u64 file_length, u32 max_width, u32 max_height,
                           int out_shm, u64 out_length, struct image_info *out) {
  struct image_job job;
  err_t e;
  if (ERROR_SUCCESS !=
      (e = image_decoder_submit(decoder, file_shm, file_length, max_width,
                                max_height, out_shm, out_length, &job))) {
    return e;
  }
  return image_decoder_result(&job, true, out);
}

err_t image_file_read(const char *path, int *out_shm, u64 *out_length) {
  void *buf;
  size_t size;
  int shm;
  if (-1 == read_whole_file(path, &buf, &size, &shm)) {
    return ERROR_NO_FILE;
  }
  if (-1 != shm) {
    *out_shm = shm;
    *out_length = size;
    return ERROR_SUCCESS;
  }

  err_t e;
  void *map;
  if (0 == size) {
    e = ERROR_INVALID_FORMAT;
  } else if (ERROR_SUCCESS == (e = sa_shm_create(size, &shm))) {
    if (ERROR_SUCCESS == (e = sa_mmap(NULL, size, PROT_READ | PROT_WRITE,
                                      MAP_SHARED, shm, 0, &map))) {
      memcpy(map, buf, size);
      UNUSED(sa_munmap(map, size));
      *out_shm = shm;
      *out_length = size;
    } else {
      close(shm);
    }
  }
  free(buf);
  return e;
}
