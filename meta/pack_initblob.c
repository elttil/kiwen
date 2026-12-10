// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
// Packs files into the initblob format: <name_len:u8><name><size:u64><data> ...
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

static void die(const char *msg) {
  fprintf(stderr, "pack_initblob: %s\n", msg);
  exit(1);
}

int main(int argc, char **argv) {
  if (argc < 4 || 0 != (argc - 2) % 2) {
    die("usage: pack_initblob <output> <name1> <file1> [<name2> <file2> ...]");
  }

  FILE *out = fopen(argv[1], "wb");
  if (!out) {
    die("could not open output file");
  }

  for (int i = 2; i < argc; i += 2) {
    const char *name = argv[i];
    const char *path = argv[i + 1];

    size_t name_len = 0;
    for (; name[name_len]; name_len++) {
    }
    if (name_len > 255) {
      die("entry name longer than 255 bytes");
    }

    FILE *in = fopen(path, "rb");
    if (!in) {
      die("could not open input file");
    }
    if (0 != fseek(in, 0, SEEK_END)) {
      die("fseek failed");
    }
    long size = ftell(in);
    if (size < 0) {
      die("ftell failed");
    }
    rewind(in);

    uint8_t *data = malloc((size_t)size);
    if (!data && size > 0) {
      die("out of memory");
    }
    if (1 != fread(data, (size_t)size, 1, in) && size > 0) {
      die("short read");
    }
    fclose(in);

    uint8_t name_len_byte = (uint8_t)name_len;
    uint64_t size64 = (uint64_t)size;

    fwrite(&name_len_byte, sizeof(name_len_byte), 1, out);
    fwrite(name, name_len, 1, out);
    fwrite(&size64, sizeof(size64), 1, out);
    if (size > 0) {
      fwrite(data, (size_t)size, 1, out);
    }

    free(data);
    printf("pack_initblob: %s (%s) -> %lu bytes\n", name, path,
           (unsigned long)size64);
  }

  fclose(out);
  return 0;
}
