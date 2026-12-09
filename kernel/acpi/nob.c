// SPDX-License-Identifier: 0BSD
// Copyright (C) 2025-2026 Anton Kling <anton@kling.gg>
// Builds acpi/libuacpi.a from the uACPI submodule. Run from kernel/:
//   acpi/nob <cc> <ar> [compiler flags...]
//   acpi/nob -clean
#define NOB_IMPLEMENTATION
#include "../nob.h"

#define SOURCE_DIR "acpi/uACPI/source"
#define INCLUDE_DIR "acpi/uACPI/include"
#define BUILD_DIR "acpi/build"
#define ARCHIVE "acpi/libuacpi.a"

int main(int argc, char **argv) {
  if (2 == argc && 0 == strcmp(argv[1], "-clean")) {
    Nob_File_Paths built = {0};
    if (nob_read_entire_dir(BUILD_DIR, &built)) {
      for (size_t i = 0; i < built.count; i++) {
        if (nob_sv_end_with(nob_sv_from_cstr(built.items[i]), ".o")) {
          nob_delete_file(nob_temp_sprintf(BUILD_DIR "/%s", built.items[i]));
        }
      }
    }
    if (nob_file_exists(ARCHIVE)) {
      nob_delete_file(ARCHIVE);
    }
    return 0;
  }
  if (argc < 3) {
    nob_log(NOB_ERROR, "usage: %s <cc> <ar> [compiler flags...] | -clean",
            argv[0]);
    return 1;
  }
  const char *cc = argv[1];
  const char *ar = argv[2];

  Nob_File_Paths children = {0};
  if (!nob_read_entire_dir(SOURCE_DIR, &children)) {
    nob_log(NOB_ERROR, "no %s: run git submodule update --init", SOURCE_DIR);
    return 1;
  }
  if (!nob_mkdir_if_not_exists(BUILD_DIR)) {
    return 1;
  }

  Nob_File_Paths objects = {0};
  Nob_Procs procs = {0};
  for (size_t i = 0; i < children.count; i++) {
    Nob_String_View name = nob_sv_from_cstr(children.items[i]);
    if (!nob_sv_end_with(name, ".c")) {
      continue;
    }
    const char *source = nob_temp_sprintf(SOURCE_DIR "/%s", children.items[i]);
    const char *object =
        nob_temp_sprintf(BUILD_DIR "/%.*s.o", (int)(name.count - 2), name.data);
    nob_da_append(&objects, object);
    if (!nob_needs_rebuild1(object, source)) {
      continue;
    }
    Nob_Cmd cmd = {0};
    nob_cmd_append(&cmd, cc, "-c", "-o", object, source);
    nob_da_append_many(&cmd, argv + 3, argc - 3);
    nob_cmd_append(&cmd, "-std=gnu11", "-O2", "-I" INCLUDE_DIR,
                   "-DUACPI_USE_BUILTIN_STRING");
    if (!nob_cmd_run(&cmd, .async = &procs)) {
      return 1;
    }
  }
  if (!nob_procs_wait(procs)) {
    return 1;
  }

  if (nob_needs_rebuild(ARCHIVE, objects.items, objects.count)) {
    if (nob_file_exists(ARCHIVE)) {
      nob_delete_file(ARCHIVE);
    }
    Nob_Cmd cmd = {0};
    nob_cmd_append(&cmd, ar, "rcs", ARCHIVE);
    nob_da_append_many(&cmd, objects.items, objects.count);
    if (!nob_cmd_run(&cmd)) {
      return 1;
    }
  }
  return 0;
}
