// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef UNIT_H
#define UNIT_H
#include <stdbool.h>
#include <stddef.h>
#include <tb/sv.h>
#include <typedefs.h>

#define UNIT_BUFFER_SIZE 4096
#define UNIT_EXEC_MAX_ARGS 16
#define UNIT_MAX_PROVIDES 8
#define UNIT_MAX_REQUIRES 16
#define UNIT_MAX_GRANTS 8
#define UNIT_MAX_SOURCES 4

struct unit_var {
  struct sv name;
  struct sv value;
};

struct unit_vars {
  size_t n_vars;
  const struct unit_var *vars;
};

struct unit_exec {
  bool from_blob;
  struct sv binary;
  size_t n_args;
  struct sv args[UNIT_EXEC_MAX_ARGS];
};

enum unit_device_type {
  UNIT_DEVICE_TYPE_PCI,
};

#define PCI_HAS_VENDOR (1 << 0)
#define PCI_HAS_DEVICE (1 << 1)
#define PCI_HAS_SUBSYSTEM (1 << 2)
#define PCI_HAS_CLASS (1 << 3)
#define PCI_HAS_SUBCLASS (1 << 4)
#define PCI_HAS_PROG_IF (1 << 5)

struct unit_device {
  enum unit_device_type type;
  u32 flags;
  u16 vendor;
  u16 device;
  u16 subsystem;
  u8 class_code;
  u8 subclass;
  u8 prog_if;
  struct sv local_name;
};

struct unit_provides {
  struct sv name;
  struct sv local_name;
};

// An empty path is the service's door itself.
struct unit_source {
  struct sv name;
  struct sv path;
};

struct unit_requires {
  size_t n_sources;
  struct unit_source sources[UNIT_MAX_SOURCES];
  struct sv local_name;
  bool read_only;
  bool optional;
};

struct unit_grant {
  struct sv name;
  struct sv local_name;
  bool optional;
};

enum unit_memory_type {
  UNIT_MEMORY_TYPE_ROOT,
  UNIT_MEMORY_TYPE_BEST_EFFORT,
  UNIT_MEMORY_TYPE_RESERVED,
};

struct unit_memory {
  enum unit_memory_type type;
  u64 virtual_limit;
  u64 resident_frames;
};

// Every sv points into buffer, or into the name and vars unit_parse() was
// given: a unit cannot be copied, and those must outlive it.
struct unit {
  char buffer[UNIT_BUFFER_SIZE];
  struct sv name;
  bool has_exec;
  struct unit_exec exec;
  bool has_device;
  struct unit_device device;
  bool has_memory;
  struct unit_memory memory;
  bool priority;
  size_t n_provides;
  struct unit_provides provides[UNIT_MAX_PROVIDES];
  size_t n_required;
  struct unit_requires required[UNIT_MAX_REQUIRES];
  size_t n_grants;
  struct unit_grant grants[UNIT_MAX_GRANTS];
};

// Logs why a unit is rejected. `u` is only valid after true.
bool unit_parse(struct sv name, struct sv src, const struct unit_vars *vars,
                struct unit *u);

#endif // UNIT_H
