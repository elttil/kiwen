// SPDX-License-Identifier: 0BSD
// Copyright (C) 2023-2026 Anton Kling <anton@kling.gg>
#include <math.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

size_t raw_write_fd(FILE *f, const unsigned char *s, size_t l) {
  size_t done = 0;
  // write() may take less than it was given, fwrite() may not.
  while (done < l) {
    ssize_t rc = write(f->fd, (const char *)s + done, l - done);
    if (rc <= 0) {
      f->has_error = 1;
      break;
    }
    done += (size_t)rc;
  }
  return done;
}

void fflush_fd(FILE *f) {
  if (0 == f->write_buffer_stored) {
    return;
  }
  // Cleared before the write, not after: a failed write must not leave
  // the bytes queued for every later flush to retry.
  size_t n = f->write_buffer_stored;
  f->write_buffer_stored = 0;
  raw_write_fd(f, f->write_buffer, n);
}

static bool ensure_write_buffer(FILE *f) {
  if (f->write_buffer) {
    return true;
  }
  f->write_buffer = malloc(BUFSIZ);
  if (!f->write_buffer) {
    return false;
  }
  f->write_buffer_size = BUFSIZ;
  f->write_buffer_stored = 0;
  f->write_buffer_owned = 1;
  return true;
}

// Each write() here is an IPC round trip to the server owning the fd,
// so callers must not flush per call.
size_t write_fd(FILE *f, const unsigned char *s, size_t l) {
  if (0 == l) {
    return 0;
  }
  // Read ahead has to be given back before a write lands where the fd is.
  // A stream that cannot seek keeps it: there it is input, not an offset.
  if (f->read_buffer_stored > 0 &&
      -1 != lseek(f->fd, -(off_t)f->read_buffer_stored, SEEK_CUR)) {
    f->read_buffer_stored = 0;
  }
  if (_IONBF == f->buffer_mode) {
    return raw_write_fd(f, s, l);
  }
  if (!ensure_write_buffer(f)) {
    return raw_write_fd(f, s, l);
  }

  size_t consumed = 0; // bytes the _IOLBF head already accounted for
  if (_IOLBF == f->buffer_mode) {
    // Only through the last newline; a tail after it stays buffered.
    size_t head = 0;
    for (size_t i = l; i > 0; i--) {
      if ('\n' == s[i - 1]) {
        head = i;
        break;
      }
    }
    if (head > 0) {
      if (head > f->write_buffer_size) {
        fflush_fd(f);
        raw_write_fd(f, s, head);
      } else {
        // Staged first so it leaves in one write() with what is pending.
        if (f->write_buffer_stored + head > f->write_buffer_size) {
          fflush_fd(f);
        }
        memcpy(f->write_buffer + f->write_buffer_stored, s, head);
        f->write_buffer_stored += head;
        fflush_fd(f);
      }
      s += head;
      l -= head;
      consumed = head;
      if (0 == l) {
        return consumed;
      }
    }
  }

  if (l > f->write_buffer_size) {
    fflush_fd(f);
    return consumed + raw_write_fd(f, s, l);
  }
  if (f->write_buffer_stored + l > f->write_buffer_size) {
    fflush_fd(f);
  }
  memcpy(f->write_buffer + f->write_buffer_stored, s, l);
  f->write_buffer_stored += l;
  return consumed + l;
}

size_t non_cache_read_fd(FILE *f, unsigned char *s, size_t l) {
  size_t done = 0;
  // read() may return less than asked before end of file, fread() may not.
  while (done < l) {
    ssize_t rc = read(f->fd, s + done, l - done);
    if (0 == rc) {
      f->is_eof = 1;
      break;
    }
    if (rc < 0) {
      f->has_error = 1;
      break;
    }
    done += (size_t)rc;
  }
  return done;
}

// The fd runs ahead of the stream by what the read buffer still holds.
static size_t read_buffer_take(FILE *f, unsigned char *s, size_t l) {
  size_t n = min(l, f->read_buffer_stored);
  memcpy(s, f->read_buffer + f->read_buffer_has_read, n);
  f->read_buffer_stored -= n;
  f->read_buffer_has_read += n;
  return n;
}

size_t read_fd(FILE *f, unsigned char *s, size_t l) {
  // Pending writes belong before the offset this read moves the fd to.
  fflush_fd(f);

  size_t done = 0;
  while (done < l) {
    if (f->read_buffer_stored > 0) {
      done += read_buffer_take(f, s + done, l - done);
      continue;
    }
    // A read this large gains nothing from a pass through the buffer.
    if (l - done >= 4096) {
      done += non_cache_read_fd(f, s + done, l - done);
      break;
    }
    if (!f->read_buffer && !(f->read_buffer = malloc(4096))) {
      done += non_cache_read_fd(f, s + done, l - done);
      break;
    }
    // One read(): a short fill is not end of file, only an empty one is.
    ssize_t got = read(f->fd, f->read_buffer, 4096);
    if (0 == got) {
      f->is_eof = 1;
    } else if (got < 0) {
      f->has_error = 1;
    }
    if (got <= 0) {
      break;
    }
    f->read_buffer_stored = (uint32_t)got;
    f->read_buffer_has_read = 0;
  }
  return done;
}

int seek_fd(FILE *stream, long offset, int whence) {
  if (SEEK_CUR == whence && 0 == offset) {
    // ftell(): must not flush or drop either buffer.
    bool at_end = stream->append && stream->write_buffer_stored > 0;
    off_t at = lseek(stream->fd, 0, at_end ? SEEK_END : SEEK_CUR);
    if (at < 0) {
      return -1;
    }
    return (int)(at - stream->read_buffer_stored + stream->write_buffer_stored);
  }
  // Pending writes belong at the offset they were written at.
  fflush_fd(stream);
  if (SEEK_CUR == whence) {
    offset -= stream->read_buffer_stored;
  }
  stream->read_buffer_stored = 0;
  return lseek(stream->fd, offset, whence);
}
