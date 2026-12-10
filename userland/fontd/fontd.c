// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <async_fs.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <log.h>
#include <mount_table.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/shm.h>
#include <sys/fontproto.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../libfsserver/fsserver.h"

#define STBTT_STATIC
#define STB_TRUETYPE_IMPLEMENTATION
#include "../libui/stb_truetype.h"

#define LOG(fmt, ...) logmsg("fontd", fmt, ##__VA_ARGS__)

// The only process that parses TrueType, so it holds nothing else: "/"
// to read FONT_DIR with, and one attach point.

#define FONT_DIR "/share/fonts"
#define MAX_FACES 8
#define MAX_ATLASES 16
#define MAX_CONNS 32

// Kept for the life of the process: stb_truetype reads `data` lazily on
// every glyph it rasterises. `data` is the whole file's size, but only the
// chunks marked in `loaded` hold the file's bytes; the rest reads as zero.
struct face {
  bool in_use;
  char name[FONT_NAME_MAX];
  unsigned char *data;
  size_t len;
  int fd;
  // `data`'s memory, attached to `fd` as `buffer` so the file's server
  // reads chunks straight into it. Not attached: chunks are read with
  // pread() instead.
  int shm;
  u64 buffer;
  bool attached;
  u8 *loaded;
  u8 *wanted;
  stbtt_fontinfo info;
};

#define FACE_CHUNK 65536

// One rasterised region per (face, pixel size), shared by every client
// that asks for it.
struct atlas {
  bool in_use;
  int face;
  u32 pixel_height;
  int shm;
  struct font_atlas *region;
  size_t bytes;
};

// A client's control channel, bound to one atlas.
struct conn {
  int od;
  int atlas;
};

static struct face faces[MAX_FACES];
static int num_faces = 0;
static struct atlas atlases[MAX_ATLASES];
static struct conn conns[MAX_CONNS];
static int num_conns = 0;

// --- faces ---

static int face_find(const char *name) {
  for (int i = 0; i < num_faces; i++) {
    if (faces[i].in_use && 0 == strcmp(faces[i].name, name)) {
      return i;
    }
  }
  return -1;
}

static bool chunk_loaded(const struct face *f, size_t chunk) {
  return f->loaded[chunk / 8] & (1u << (chunk % 8));
}

static void chunk_set(u8 *bits, size_t chunk) {
  bits[chunk / 8] |= (u8)(1u << (chunk % 8));
}

// Marks the chunks of [offset, offset + length) for the next face_fetch().
// True if any of them is not loaded yet.
static bool face_want(struct face *f, size_t offset, size_t length) {
  if (offset >= f->len || 0 == length) {
    return false;
  }
  if (length > f->len - offset) {
    length = f->len - offset;
  }
  bool missing = false;
  size_t last = (offset + length - 1) / FACE_CHUNK;
  for (size_t c = offset / FACE_CHUNK; c <= last; c++) {
    if (!chunk_loaded(f, c)) {
      chunk_set(f->wanted, c);
      missing = true;
    }
  }
  return missing;
}

#define FACE_FETCH_MAX 32

struct face_run {
  u64 request;
  bool sent;
  size_t start;
  size_t length;
};

static bool face_read_run(struct face *f, size_t start, size_t length) {
  ssize_t n = pread(f->fd, f->data + start, length, (off_t)start);
  if (n < 0 || (size_t)n != length) {
    LOG("%s: read of %lu bytes at %lu failed: %s (errno %d)\n", f->name,
        (unsigned long)length, (unsigned long)start, strerror(errno), errno);
    return false;
  }
  return true;
}

// [start, start + length) into `data` through the attached buffer, asking
// again for what each reply falls short of. The bytes that arrived.
static size_t face_read_buf(struct face *f, size_t start, size_t length) {
  size_t got = 0;
  while (got < length) {
    u64 request;
    size_t n = 0;
    if (ERROR_SUCCESS != pread_buf_async(f->fd, f->buffer, start + got,
                                         length - got, start + got,
                                         &request)) {
      break;
    }
    if (ERROR_SUCCESS != pread_buf_result(request, &n)) {
      break;
    }
    if (0 == n) {
      break;
    }
    got += n;
  }
  return got;
}

static bool face_collect(struct face *f, struct face_run *run) {
  size_t got = 0;
  if (run->sent) {
    if (ERROR_SUCCESS == pread_buf_result(run->request, &got)) {
      if (0 < got) {
        got += face_read_buf(f, run->start + got, run->length - got);
      }
    }
  }
  // What the buffer did not bring, read with pread().
  if (got < run->length) {
    if (!face_read_run(f, run->start + got, run->length - got)) {
      return false;
    }
  }
  size_t last = (run->start + run->length - 1) / FACE_CHUNK;
  for (size_t c = run->start / FACE_CHUNK; c <= last; c++) {
    chunk_set(f->loaded, c);
  }
  return true;
}

static bool chunk_wanted(const struct face *f, size_t chunk) {
  return f->wanted[chunk / 8] & (1u << (chunk % 8));
}

static bool face_fetch(struct face *f) {
  struct face_run runs[FACE_FETCH_MAX];
  size_t num_runs = 0;
  size_t chunks = (f->len + FACE_CHUNK - 1) / FACE_CHUNK;
  bool ok = true;
  for (size_t c = 0; c < chunks; c++) {
    if (!chunk_wanted(f, c)) {
      continue;
    }
    size_t run = 1;
    while (c + run < chunks && chunk_wanted(f, c + run)) {
      run++;
    }
    struct face_run *r = &runs[num_runs++];
    r->start = c * FACE_CHUNK;
    r->length = run * FACE_CHUNK;
    if (r->length > f->len - r->start) {
      r->length = f->len - r->start;
    }
    c += run - 1;
    // Not sent: face_collect() reads it with pread().
    r->sent = false;
    if (f->attached) {
      if (ERROR_SUCCESS == pread_buf_async(f->fd, f->buffer, r->start,
                                           r->length, r->start,
                                           &r->request)) {
        r->sent = true;
      }
    }
    if (FACE_FETCH_MAX == num_runs) {
      for (size_t i = 0; i < num_runs; i++) {
        ok &= face_collect(f, &runs[i]);
      }
      num_runs = 0;
    }
  }
  for (size_t i = 0; i < num_runs; i++) {
    ok &= face_collect(f, &runs[i]);
  }
  memset(f->wanted, 0, (chunks + 7) / 8);
  return ok;
}

static bool face_ensure(struct face *f, size_t offset, size_t length) {
  face_want(f, offset, length);
  return face_fetch(f);
}

// A font without `glyf` (CFF) or a collection is read whole.
static bool face_ensure_tables(struct face *f) {
  if (!face_ensure(f, 0, 12)) {
    return false;
  }
  if (0 == memcmp(f->data, "ttcf", 4)) {
    return face_ensure(f, 0, f->len);
  }
  u32 num_tables = ttUSHORT(f->data + 4);
  if (!face_ensure(f, 12, 16 * (size_t)num_tables)) {
    return false;
  }
  bool has_glyf = false;
  for (u32 i = 0; i < num_tables; i++) {
    has_glyf |= 0 == memcmp(f->data + 12 + 16 * i, "glyf", 4);
  }
  if (!has_glyf) {
    return face_ensure(f, 0, f->len);
  }
  static const char *const needed[] = {"cmap", "head", "hhea", "hmtx",
                                       "loca", "maxp", "kern"};
  for (u32 i = 0; i < num_tables; i++) {
    const u8 *entry = f->data + 12 + 16 * i;
    u32 offset = ttULONG((u8 *)entry + 8);
    u32 length = ttULONG((u8 *)entry + 12);
    bool want = length <= FACE_CHUNK && 0 != memcmp(entry, "glyf", 4);
    for (size_t k = 0; k < sizeof(needed) / sizeof(needed[0]); k++) {
      want |= 0 == memcmp(entry, needed[k], 4);
    }
    if (want) {
      face_want(f, offset, length);
    }
  }
  return face_fetch(f);
}

// False if the glyph has no outline.
static bool glyph_range(const struct face *f, int glyph, u32 *out_start,
                        u32 *out_end) {
  const stbtt_fontinfo *info = &f->info;
  if (!info->glyf || glyph < 0 || glyph >= info->numGlyphs) {
    return false;
  }
  u32 start, end;
  if (0 == info->indexToLocFormat) {
    start = 2 * (u32)ttUSHORT(f->data + info->loca + glyph * 2);
    end = 2 * (u32)ttUSHORT(f->data + info->loca + glyph * 2 + 2);
  } else {
    start = ttULONG(f->data + info->loca + glyph * 4);
    end = ttULONG(f->data + info->loca + glyph * 4 + 4);
  }
  if (end <= start || (size_t)info->glyf + end > f->len) {
    return false;
  }
  *out_start = start + (u32)info->glyf;
  *out_end = end + (u32)info->glyf;
  return true;
}

// True if anything was missing.
static bool face_want_glyph(struct face *f, int glyph, int depth) {
  u32 start, end;
  if (depth > 8 || !glyph_range(f, glyph, &start, &end)) {
    return false;
  }
  if (face_want(f, start, end - start)) {
    return true;
  }
  if (end - start < 10 || ttSHORT(f->data + start) >= 0) {
    return false;
  }
  bool missing = false;
  u8 *comp = f->data + start + 10;
  u8 *limit = f->data + end;
  for (;;) {
    if (comp + 4 > limit) {
      return missing;
    }
    u16 flags = ttUSHORT(comp);
    int component = ttUSHORT(comp + 2);
    comp += 4;
    comp += (flags & 1) ? 4 : 2;
    if (flags & (1 << 3)) {
      comp += 2;
    } else if (flags & (1 << 6)) {
      comp += 4;
    } else if (flags & (1 << 7)) {
      comp += 8;
    }
    missing |= face_want_glyph(f, component, depth + 1);
    if (!(flags & (1 << 5))) {
      return missing;
    }
  }
}

static bool face_ensure_glyph(struct face *f, int glyph) {
  for (int pass = 0; pass < 8 && face_want_glyph(f, glyph, 0); pass++) {
    if (!face_fetch(f)) {
      return false;
    }
  }
  return true;
}

// Shared memory, so the file's server can read into it, and lazily backed,
// so pages no chunk is read into are never backed. Attaching it to `fd` may
// fail; chunks are then read with pread().
static bool face_memory(struct face *f, int fd, size_t len) {
  void *mapped;
  if (ERROR_SUCCESS != sa_shm_create(len, &f->shm)) {
    return false;
  }
  if (ERROR_SUCCESS != sa_mmap(NULL, len, PROT_READ | PROT_WRITE, MAP_SHARED,
                               f->shm, 0, &mapped)) {
    sa_close(f->shm);
    return false;
  }
  f->data = mapped;
  f->len = len;
  f->attached = ERROR_SUCCESS == fs_attach_once(fd, f->shm, len, &f->buffer);
  return true;
}

// Before `fd` closes, which ends the attachment.
static void face_memory_free(struct face *f) {
  (void)sa_munmap(f->data, f->len);
  sa_close(f->shm);
}

static bool face_load(const char *name, int *out_slot) {
  int slot = face_find(name);
  if (-1 != slot) {
    *out_slot = slot;
    return true;
  }
  if (num_faces >= MAX_FACES) {
    LOG("cannot load %s: all %d face slots in use\n", name, MAX_FACES);
    return false;
  }

  char path[192];
  snprintf(path, sizeof(path), "%s/%s", FONT_DIR, name);

  int fd = open(path, O_RDONLY);
  struct stat st;
  if (-1 == fd || 0 != fstat(fd, &st) || st.st_size <= 0) {
    LOG("could not read %s: %s (errno %d)\n", path, strerror(errno), errno);
    if (-1 != fd) {
      close(fd);
    }
    return false;
  }
  size_t len = (size_t)st.st_size;
  slot = num_faces;
  struct face *f = &faces[slot];
  if (!face_memory(f, fd, len)) {
    LOG("no memory for %s (%lu bytes)\n", path, (unsigned long)len);
    close(fd);
    return false;
  }
  size_t bitmap_bytes = (len + FACE_CHUNK - 1) / FACE_CHUNK / 8 + 1;
  u8 *loaded = calloc(bitmap_bytes, 1);
  u8 *wanted = calloc(bitmap_bytes, 1);
  if (!loaded || !wanted) {
    LOG("no memory for %s (%lu bytes)\n", path, (unsigned long)len);
    face_memory_free(f);
    close(fd);
    return false;
  }

  f->fd = fd;
  f->loaded = loaded;
  f->wanted = wanted;
  strlcpy(f->name, name, sizeof(f->name));
  if (!face_ensure_tables(f) ||
      !stbtt_InitFont(&f->info, f->data,
                      stbtt_GetFontOffsetForIndex(f->data, 0))) {
    LOG("%s is not a font we understand\n", name);
    face_memory_free(f);
    free(loaded);
    free(wanted);
    close(fd);
    return false;
  }
  faces[slot].in_use = true;
  num_faces++;
  LOG("loaded %s (%d glyphs, %lu bytes)\n", name, faces[slot].info.numGlyphs,
      (unsigned long)len);
  *out_slot = slot;
  return true;
}

static void face_prefetch_ascii(struct face *f) {
  for (int pass = 0; pass < 8; pass++) {
    bool missing = false;
    for (u32 c = 32; c <= 126; c++) {
      missing |= face_want_glyph(f, stbtt_FindGlyphIndex(&f->info, (int)c), 0);
    }
    if (!missing || !face_fetch(f)) {
      return;
    }
  }
}

static void face_preload_all(void) {
  int dir = open(FONT_DIR, O_RDONLY);
  if (-1 == dir) {
    return;
  }
  u64 cookie = 0;
  struct dirent e;
  while (ERROR_SUCCESS == fs_getdent_once(dir, cookie, &e)) {
    cookie = e.d_off;
    char name[FONT_NAME_MAX];
    if ('.' == e.d_name[0] || e.d_namelength >= sizeof(name)) {
      continue;
    }
    memcpy(name, e.d_name, e.d_namelength);
    name[e.d_namelength] = '\0';
    int slot;
    if (face_load(name, &slot)) {
      face_prefetch_ascii(&faces[slot]);
    }
    // A client waiting for one face is not kept waiting for the rest.
    fs_server_wait(1);
    fs_server_dispatch();
  }
  close(dir);
}

// --- atlases ---

// Generous: a region other processes have mapped cannot grow, and it
// has to hold the printable ASCII pre-fill plus everything appended later.
static size_t atlas_sheet_bytes(u32 pixel_height) {
  // Worst-case cell for this size, times the table capacity.
  size_t cell = (size_t)(pixel_height + 4) * (pixel_height + 4);
  return cell * 160;
}

static bool atlas_append(struct atlas *a, u32 codepoint) {
  struct font_atlas *r = a->region;
  const struct font_glyph *found;
  err_t e;
  if (ERROR_SUCCESS == (e = font_find(r, codepoint, &found))) {
    return true;
  }
  sa_assert_check(ERROR_NO_FILE == e);
  if (r->glyph_count >= FONT_GLYPH_MAX) {
    return false;
  }

  struct face *f = &faces[a->face];
  float scale = stbtt_ScaleForPixelHeight(&f->info, (float)a->pixel_height);

  int w = 0, h = 0, xoff = 0, yoff = 0;
  unsigned char *bm = NULL;
  if (face_ensure_glyph(f, stbtt_FindGlyphIndex(&f->info, (int)codepoint))) {
    bm = stbtt_GetCodepointBitmap(&f->info, 0, scale, (int)codepoint, &w, &h,
                                  &xoff, &yoff);
  }
  // Recorded with zero size even without a glyph, or every draw of it
  // would ask again.
  if (!bm) {
    w = h = 0;
  }

  size_t need = (size_t)w * h;
  if (r->sheet_used + need > r->sheet_bytes) {
    if (bm) {
      stbtt_FreeBitmap(bm, NULL);
    }
    return false;
  }

  u32 at = r->sheet_used;
  if (bm) {
    memcpy((u8 *)r + r->sheet_offset + at, bm, need);
    stbtt_FreeBitmap(bm, NULL);
  }

  int advance, lsb;
  stbtt_GetCodepointHMetrics(&f->info, (int)codepoint, &advance, &lsb);

  u32 slot = r->glyph_count;
  r->glyphs[slot].codepoint = codepoint;
  r->glyphs[slot].sheet_offset = at;
  r->glyphs[slot].w = (u16)w;
  r->glyphs[slot].h = (u16)h;
  r->glyphs[slot].xoff = (i16)xoff;
  r->glyphs[slot].yoff = (i16)yoff;
  r->glyphs[slot].advance = (u16)(advance * scale + 0.5f);
  r->glyphs[slot].reserved = 0;

  r->sheet_used = at + (u32)need;

  // Publishes the glyph to readers, so it comes after pixels and entry.
  r->glyph_count = slot + 1;
  r->generation++;
  return true;
}

static err_t atlas_get(int face, u32 pixel_height, int *out_slot) {
  for (int i = 0; i < MAX_ATLASES; i++) {
    if (atlases[i].in_use && atlases[i].face == face &&
        atlases[i].pixel_height == pixel_height) {
      *out_slot = i;
      return ERROR_SUCCESS;
    }
  }
  int slot = -1;
  for (int i = 0; i < MAX_ATLASES; i++) {
    if (!atlases[i].in_use) {
      slot = i;
      break;
    }
  }
  if (-1 == slot) {
    return ERROR_NO_MEMORY;
  }

  size_t sheet = atlas_sheet_bytes(pixel_height);
  size_t header = sizeof(struct font_atlas);
  size_t bytes = header + sheet;

  err_t e;
  int shm;
  if (ERROR_SUCCESS != (e = sa_shm_create(bytes, &shm))) {
    return e;
  }
  void *ptr;
  if (ERROR_SUCCESS != (e = sa_mmap(NULL, bytes, PROT_READ | PROT_WRITE,
                                    MAP_SHARED, shm, 0, &ptr))) {
    close(shm);
    return e;
  }
  memset(ptr, 0, bytes);

  struct face *f = &faces[face];
  struct font_atlas *r = ptr;
  r->magic = FONT_ATLAS_MAGIC;
  r->version = FONT_ATLAS_VERSION;
  r->pixel_height = pixel_height;

  float scale = stbtt_ScaleForPixelHeight(&f->info, (float)pixel_height);
  int ascent, descent, gap;
  stbtt_GetFontVMetrics(&f->info, &ascent, &descent, &gap);
  r->ascent = (i32)(ascent * scale);
  r->descent = (i32)(descent * scale);
  r->line_height = (u32)((ascent - descent + gap) * scale);

  int adv_i, adv_w, lsb;
  stbtt_GetCodepointHMetrics(&f->info, 'i', &adv_i, &lsb);
  stbtt_GetCodepointHMetrics(&f->info, 'W', &adv_w, &lsb);
  r->fixed_advance = (adv_i == adv_w) ? (u32)(adv_i * scale + 0.5f) : 0;

  r->sheet_offset = (u32)header;
  r->sheet_bytes = (u32)sheet;
  r->sheet_used = 0;

  atlases[slot].in_use = true;
  atlases[slot].face = face;
  atlases[slot].pixel_height = pixel_height;
  atlases[slot].shm = shm;
  atlases[slot].region = r;
  atlases[slot].bytes = bytes;

  // Printable ASCII up front, so the common case needs no round trip.
  face_prefetch_ascii(f);
  for (u32 c = 32; c <= 126; c++) {
    atlas_append(&atlases[slot], c);
  }
  LOG("%s at %upx: %u glyphs, %u/%u sheet bytes%s\n", f->name, pixel_height,
      r->glyph_count, r->sheet_used, r->sheet_bytes,
      r->fixed_advance ? ", monospace" : "");
  *out_slot = slot;
  return ERROR_SUCCESS;
}

// --- connections ---

static int conn_find(int od) {
  for (int i = 0; i < num_conns; i++) {
    if (conns[i].od == od) {
      return i;
    }
  }
  return -1;
}

// --- served protocol ---
//
// Opening "<face>/<pixels>" mints a control channel; opening "atlas"
// on that returns the region. Two steps for the same reason an audio
// stream takes two: an OPEN reply carries exactly one od, and the
// channel is what lets a client ask for a glyph afterwards.

static err_t fontd_open(struct fs_server_request *r) {
  const char *path = r->path;
  int slot = conn_find(r->connection);
  if (-1 != slot) {
    if (0 != strcmp(path, "atlas")) {
      return ERROR_NO_FILE;
    }
    // The atlas stays ours; the client gets a dup.
    return sa_dup(atlases[conns[slot].atlas].shm, 0, &r->handoff);
  }

  // "<face>/<pixels>" on the public connection.
  const char *slash = strrchr(path, '/');
  if (!slash || slash == path) {
    return ERROR_NO_FILE;
  }
  char name[FONT_NAME_MAX];
  size_t name_len = (size_t)(slash - path);
  if (name_len >= sizeof(name)) {
    return ERROR_NO_FILE;
  }
  memcpy(name, path, name_len);
  name[name_len] = '\0';

  int px = atoi(slash + 1);
  if (px < 6 || px > 128) {
    return ERROR_INVALID_ARGUMENT;
  }

  int face;
  if (!face_load(name, &face)) {
    return ERROR_NO_FILE;
  }
  int atlas;
  err_t e;
  if (ERROR_SUCCESS != (e = atlas_get(face, (u32)px, &atlas))) {
    return e;
  }
  if (num_conns >= MAX_CONNS) {
    return ERROR_NO_MEMORY;
  }

  int reader, writer;
  if (ERROR_SUCCESS != (e = sa_channel(&reader, &writer))) {
    return e;
  }
  conns[num_conns].od = reader;
  conns[num_conns].atlas = atlas;
  num_conns++;

  r->handoff = writer;
  r->server = reader;
  return ERROR_SUCCESS;
}

static err_t fontd_write(struct fs_server_request *r) {
  int slot = conn_find(r->connection);
  if (-1 == slot) {
    return ERROR_INVALID_ARGUMENT;
  }
  if (r->count < sizeof(struct font_request)) {
    return ERROR_INVALID_ARGUMENT;
  }
  struct font_request req;
  memcpy(&req, r->buf, sizeof(req));
  if (FONT_REQ_GLYPH != req.type) {
    return ERROR_OPERATION_NOT_SUPPORTED;
  }
  // The client's write() returns only after this, glyph already visible.
  if (!atlas_append(&atlases[conns[slot].atlas], req.codepoint)) {
    return ERROR_EXHAUSTED;
  }
  r->length = r->count;
  return ERROR_SUCCESS;
}

// Lists what is installed, not what is loaded.
// Passes FONT_DIR's own cookies through.
static err_t fontd_getdent(struct fs_server_request *r) {
  struct fs_dirents out = {r->buf, r->count, 0};
  u64 cookie = r->offset;
  struct dirent e;
  err_t status;
  if (-1 != conn_find(r->connection)) {
    return ERROR_NOT_A_DIRECTORY;
  }
  int dir = open(FONT_DIR, O_RDONLY);
  if (-1 == dir) {
    return ERROR_NO_FILE;
  }
  for (;;) {
    status = fs_getdent_once(dir, cookie, &e);
    if (ERROR_SUCCESS != status) {
      break;
    }
    if ('.' != e.d_name[0]) {
      if (!fs_dirents_put(&out, e.d_off, e.d_ino, e.d_name,
                          e.d_namelength)) {
        break;
      }
    }
    cookie = e.d_off;
  }
  close(dir);
  r->length = out.used;
  if (ERROR_END_OF_DIRECTORY == status && 0 != out.used) {
    return ERROR_SUCCESS;
  }
  return status;
}

static void fontd_close(int connection) {
  int slot = conn_find(connection);
  if (-1 != slot) {
    // The atlas stays: another client may still have it mapped.
    conns[slot] = conns[--num_conns];
  }
  close(connection);
}

static const struct fs_server_ops fontd_ops = {
    .open = fontd_open,
    .write = fontd_write,
    .getdent = fontd_getdent,
    .close = fontd_close,
};

int main(int argc, char **argv) {
  if (argc < 3) {
    LOG("usage: fontd <root-path> <serve-path>\n");
    return 1;
  }

  int root;
  if (-1 == mount_table_resolve(argv[1], &root, NULL)) {
    LOG("'%s' not in our mount table\n", argv[1]);
    return 1;
  }
  mount_table_add("/", root);

  int reader;
  if (-1 == mount_table_resolve(argv[2], &reader, NULL)) {
    LOG("'%s' not in our mount table\n", argv[2]);
    return 1;
  }

  LOG("serving '%s'\n", argv[2]);

  int channels[] = {reader};
  if (!fs_server_init(channels, 1, &fontd_ops)) {
    return 1;
  }
  face_preload_all();
  for (;;) {
    fs_server_wait(-1);
    fs_server_dispatch();
  }

}
