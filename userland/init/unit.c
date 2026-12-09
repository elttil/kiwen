// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include "unit.h"
#include <log.h>
#include <string.h>

#define LOG(fmt, ...) logmsg("init", fmt, ##__VA_ARGS__)

#define FRAME_SIZE 4096

static struct sv unit_word(struct sv *value) {
  *value = sv_skip_chars(*value, " \t\r");
  return sv_split_space(*value, value);
}

static bool unit_end(struct sv value) {
  return 0 == sv_length(sv_skip_chars(value, " \t\r"));
}

static bool unit_ends_with(struct sv s, char c) {
  return c == sv_peek(sv_take_end(s, NULL, 1));
}

static bool unit_expand(const struct unit_vars *vars, struct sv *word) {
  struct sv name;
  if (!sv_try_eat(*word, &name, C_TO_SV("$"))) {
    return true;
  }
  for (size_t i = 0; i < vars->n_vars; i++) {
    if (sv_eq(vars->vars[i].name, name)) {
      *word = vars->vars[i].value;
      return true;
    }
  }
  return false;
}

static bool unit_parse_hex(struct sv s, u32 max, u32 *out) {
  if (0 == sv_length(s) || sv_length(s) > 8) {
    return false;
  }
  u32 r = 0;
  for (size_t i = 0; i < sv_length(s); i++) {
    char c = sv_buffer(s)[i];
    u32 digit;
    if (c >= '0' && c <= '9') {
      digit = c - '0';
    } else if (c >= 'a' && c <= 'f') {
      digit = c - 'a' + 10;
    } else if (c >= 'A' && c <= 'F') {
      digit = c - 'A' + 10;
    } else {
      return false;
    }
    r = (r << 4) | digit;
  }
  if (r > max) {
    return false;
  }
  *out = r;
  return true;
}

static bool unit_parse_size(struct sv s, u64 *out) {
  struct sv suffix;
  int got_num;
  u64 n = sv_parse_unsigned_number(s, &suffix, &got_num);
  // Nine digits with the largest suffix still fit a u64.
  if (!got_num || sv_length(s) - sv_length(suffix) > 9) {
    return false;
  }
  if (sv_eq(suffix, C_TO_SV("K"))) {
    *out = n << 10;
  } else if (sv_eq(suffix, C_TO_SV("M"))) {
    *out = n << 20;
  } else if (sv_eq(suffix, C_TO_SV("G"))) {
    *out = n << 30;
  } else {
    return false;
  }
  return true;
}

static bool unit_parse_as(struct sv *value, struct sv *local_name) {
  if (!sv_eq(unit_word(value), C_TO_SV("as"))) {
    return false;
  }
  *local_name = unit_word(value);
  return 0 != sv_length(*local_name);
}

static bool unit_parse_flag(struct sv value, const char *flag, bool *out) {
  struct sv word = unit_word(&value);
  *out = sv_eq(word, C_TO_SV(flag));
  if (!*out && 0 != sv_length(word)) {
    return false;
  }
  return unit_end(value);
}

static bool unit_parse_exec(struct unit *u, const struct unit_vars *vars,
                            struct sv value) {
  if (u->has_exec) {
    return false;
  }
  struct sv binary = unit_word(&value);
  u->exec.from_blob = sv_try_eat(binary, &binary, C_TO_SV("blob:"));
  if (0 == sv_length(binary)) {
    return false;
  }
  u->exec.binary = binary;

  u->exec.n_args = 0;
  for (;;) {
    struct sv arg = unit_word(&value);
    if (0 == sv_length(arg)) {
      break;
    }
    if (UNIT_EXEC_MAX_ARGS == u->exec.n_args) {
      return false;
    }
    if (!unit_expand(vars, &arg)) {
      return false;
    }
    u->exec.args[u->exec.n_args] = arg;
    u->exec.n_args++;
  }
  u->has_exec = true;
  return unit_end(value);
}

static bool unit_parse_pci_class(struct unit_device *d, struct sv v) {
  if (d->flags & PCI_HAS_CLASS) {
    return false;
  }
  if (unit_ends_with(v, ':')) {
    return false;
  }
  u32 n;
  if (!unit_parse_hex(sv_split_delim(v, &v, ':'), 0xFF, &n)) {
    return false;
  }
  d->class_code = n;
  d->flags |= PCI_HAS_CLASS;
  if (0 == sv_length(v)) {
    return true;
  }
  if (!unit_parse_hex(sv_split_delim(v, &v, ':'), 0xFF, &n)) {
    return false;
  }
  d->subclass = n;
  d->flags |= PCI_HAS_SUBCLASS;
  if (0 == sv_length(v)) {
    return true;
  }
  if (!unit_parse_hex(v, 0xFF, &n)) {
    return false;
  }
  d->prog_if = n;
  d->flags |= PCI_HAS_PROG_IF;
  return true;
}

static bool unit_parse_pci_id(struct unit_device *d, u32 flag, u16 *field,
                              struct sv v) {
  if (d->flags & flag) {
    return false;
  }
  u32 n;
  if (!unit_parse_hex(v, 0xFFFF, &n)) {
    return false;
  }
  *field = n;
  d->flags |= flag;
  return true;
}

static bool unit_parse_device(struct unit *u, const struct unit_vars *vars,
                              struct sv value) {
  if (u->has_device) {
    return false;
  }
  struct sv type = unit_word(&value);
  if (!sv_eq(type, C_TO_SV("pci"))) {
    return false;
  }
  u->device.type = UNIT_DEVICE_TYPE_PCI;
  u->device.flags = 0;

  for (;;) {
    struct sv arg = unit_word(&value);
    if (0 == sv_length(arg)) {
      return false;
    }
    if (sv_eq(arg, C_TO_SV("as"))) {
      break;
    }

    struct sv l = arg;
    struct sv k = sv_split_delim(l, &l, '=');
    struct sv v = l;
    if (!unit_expand(vars, &v)) {
      return false;
    }

    bool ok = false;
    if (sv_eq(k, C_TO_SV("vendor"))) {
      ok = unit_parse_pci_id(&u->device, PCI_HAS_VENDOR, &u->device.vendor, v);
    } else if (sv_eq(k, C_TO_SV("device"))) {
      ok = unit_parse_pci_id(&u->device, PCI_HAS_DEVICE, &u->device.device, v);
    } else if (sv_eq(k, C_TO_SV("subsystem"))) {
      ok = unit_parse_pci_id(&u->device, PCI_HAS_SUBSYSTEM,
                             &u->device.subsystem, v);
    } else if (sv_eq(k, C_TO_SV("class"))) {
      ok = unit_parse_pci_class(&u->device, v);
    }
    if (!ok) {
      return false;
    }
  }
  if (0 == u->device.flags) {
    return false;
  }

  u->device.local_name = unit_word(&value);
  if (0 == sv_length(u->device.local_name)) {
    return false;
  }
  u->has_device = true;
  return unit_end(value);
}

static bool unit_parse_provides(struct unit *u, struct sv value) {
  if (UNIT_MAX_PROVIDES == u->n_provides) {
    return false;
  }
  struct unit_provides *p = &u->provides[u->n_provides];
  p->name = unit_word(&value);
  if (0 == sv_length(p->name)) {
    return false;
  }
  if (!unit_parse_as(&value, &p->local_name)) {
    return false;
  }
  if (!unit_end(value)) {
    return false;
  }
  u->n_provides++;
  return true;
}

static bool unit_parse_source(struct unit_source *s, struct sv value) {
  if (unit_ends_with(value, ':')) {
    return false;
  }
  s->name = sv_split_delim(value, &s->path, ':');
  return 0 != sv_length(s->name);
}

static bool unit_parse_requires(struct unit *u, const struct unit_vars *vars,
                                struct sv value) {
  if (UNIT_MAX_REQUIRES == u->n_required) {
    return false;
  }
  struct unit_requires *r = &u->required[u->n_required];

  struct sv sources = unit_word(&value);
  if (!unit_expand(vars, &sources)) {
    return false;
  }
  if (unit_ends_with(sources, ',')) {
    return false;
  }
  r->n_sources = 0;
  for (;;) {
    if (UNIT_MAX_SOURCES == r->n_sources) {
      return false;
    }
    struct sv source = sv_split_delim(sources, &sources, ',');
    if (!unit_parse_source(&r->sources[r->n_sources], source)) {
      return false;
    }
    r->n_sources++;
    if (0 == sv_length(sources)) {
      break;
    }
  }

  if (!unit_parse_as(&value, &r->local_name)) {
    return false;
  }
  struct sv word = unit_word(&value);
  r->read_only = sv_eq(word, C_TO_SV("ro"));
  if (r->read_only) {
    word = unit_word(&value);
  }
  r->optional = sv_eq(word, C_TO_SV("optional"));
  if (r->optional) {
    word = unit_word(&value);
  }
  if (0 != sv_length(word)) {
    return false;
  }
  u->n_required++;
  return true;
}

static bool unit_parse_grant(struct unit *u, struct sv value) {
  if (UNIT_MAX_GRANTS == u->n_grants) {
    return false;
  }
  struct unit_grant *g = &u->grants[u->n_grants];
  g->name = unit_word(&value);
  if (0 == sv_length(g->name)) {
    return false;
  }
  if (!unit_parse_as(&value, &g->local_name)) {
    return false;
  }
  if (!unit_parse_flag(value, "optional", &g->optional)) {
    return false;
  }
  u->n_grants++;
  return true;
}

static bool unit_parse_memory(struct unit *u, struct sv value) {
  if (u->has_memory) {
    return false;
  }
  u->has_memory = true;
  struct sv word = unit_word(&value);
  if (sv_eq(word, C_TO_SV("root"))) {
    u->memory.type = UNIT_MEMORY_TYPE_ROOT;
    return unit_end(value);
  }

  if (!unit_parse_size(word, &u->memory.virtual_limit)) {
    return false;
  }
  u64 resident;
  if (!unit_parse_size(unit_word(&value), &resident)) {
    return false;
  }
  if (0 != resident % FRAME_SIZE) {
    return false;
  }
  u->memory.resident_frames = resident / FRAME_SIZE;

  bool reserved;
  if (!unit_parse_flag(value, "reserved", &reserved)) {
    return false;
  }
  u->memory.type =
      reserved ? UNIT_MEMORY_TYPE_RESERVED : UNIT_MEMORY_TYPE_BEST_EFFORT;
  return true;
}

bool unit_parse(struct sv name, struct sv src, const struct unit_vars *vars,
                struct unit *u) {
  if (sv_length(src) > sizeof(u->buffer)) {
    LOG("unit '" SV_FMT "': larger than %u bytes\n", SV_FMT_ARG(name),
        (unsigned)sizeof(u->buffer));
    return false;
  }

  memset(u, 0, sizeof(*u));
  u->name = name;
  memcpy(u->buffer, sv_buffer(src), sv_length(src));
  struct sv rest = sv_init(u->buffer, sv_length(src));
  for (unsigned line_number = 1; 0 != sv_length(rest); line_number++) {
    struct sv line = sv_split_delim(rest, &rest, '\n');
    line = sv_split_delim(line, NULL, '#');
    struct sv whole_line = line;

    struct sv key = sv_trim(sv_split_delim(line, &line, '='));
    struct sv value = line;

    bool ok = false;
    if (0 == sv_length(key)) {
      ok = unit_end(value);
    } else if (sv_eq(key, C_TO_SV("exec"))) {
      ok = unit_parse_exec(u, vars, value);
    } else if (sv_eq(key, C_TO_SV("device"))) {
      ok = unit_parse_device(u, vars, value);
    } else if (sv_eq(key, C_TO_SV("provides"))) {
      ok = unit_parse_provides(u, value);
    } else if (sv_eq(key, C_TO_SV("requires"))) {
      ok = unit_parse_requires(u, vars, value);
    } else if (sv_eq(key, C_TO_SV("grant"))) {
      ok = unit_parse_grant(u, value);
    } else if (sv_eq(key, C_TO_SV("memory"))) {
      ok = unit_parse_memory(u, value);
    } else if (sv_eq(key, C_TO_SV("priority"))) {
      u->priority = true;
      ok = unit_end(value);
    }
    if (!ok) {
      LOG("unit '" SV_FMT "': bad line %u: '" SV_FMT "'\n", SV_FMT_ARG(name),
          line_number, SV_FMT_ARG(whole_line));
      return false;
    }
  }

  if (!u->has_exec || !u->has_memory) {
    LOG("unit '" SV_FMT "': needs both exec and memory\n", SV_FMT_ARG(name));
    return false;
  }
  return true;
}
