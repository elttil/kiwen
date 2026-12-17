// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <async_fs.h>
#include <dirent.h>
#include <embedded_blob.h>
#include <error.h>
#include <fcntl.h>
#include <limits.h>
#include <log.h>
#include <mount_table.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/pci.h>
#include <sys/uptime.h>
#include <sys/usage.h>
#include <sys/wait.h>
#include <syscalls.h>
#include <tb/sv.h>
#include <unistd.h>

#include "unit.h"

#define LOG(fmt, ...) logmsg("init", fmt, ##__VA_ARGS__)

// Embedded because they start before any filesystem exists.
extern char _binary_services_blob_bin_start[];
extern char _binary_services_blob_bin_end[];

static bool blob_find(const char *name, const void **out_address,
                      size_t *out_size) {
  size_t length =
      (size_t)(_binary_services_blob_bin_end - _binary_services_blob_bin_start);
  return embedded_blob_find(_binary_services_blob_bin_start, length, name,
                            out_address, out_size);
}

static bool sv_to_c(struct sv s, char *out, size_t size) {
  return sv_to_cstring_buffer(s, out, size) < size;
}

// Exact: with "/" mounted, every path resolves to something.
static bool mount_find(const char *path, int *out_od) {
  int od;
  const char *remainder;
  if (-1 == mount_table_resolve(path, &od, &remainder) || '\0' != *remainder) {
    return false;
  }
  *out_od = od;
  return true;
}

#define MAX_FUNCTIONS 64
static struct pci_listing listings[MAX_FUNCTIONS];
static bool listings_claimed[MAX_FUNCTIONS];
static size_t listings_count;
static int pci_bus = -1;

static bool devices_list(void) {
  if (!mount_find("/hw/pci", &pci_bus)) {
    LOG("no \"/hw/pci\" in our mount table\n");
    return false;
  }
  u64 total = 0;
  err_t e;
  if (ERROR_SUCCESS !=
      (e = sa_pci_list(pci_bus, listings, MAX_FUNCTIONS, &total))) {
    LOG("listing the PCI bus failed: %s (%d)\n", error_name(e), e);
    return false;
  }
  listings_count = total < MAX_FUNCTIONS ? total : MAX_FUNCTIONS;
  if (total > listings_count) {
    LOG("%lu PCI functions, ignoring all past %lu\n", total, listings_count);
  }
  return true;
}

// Subsystem vendor in the low half, subsystem id in the high.
#define PCI_CONFIG_SUBSYSTEM 0x2C

static bool device_matches(const struct unit_device *d,
                           const struct pci_listing *f) {
  const struct pci_description *p = &f->description;
  if ((d->flags & PCI_HAS_VENDOR) && d->vendor != p->vendor) {
    return false;
  }
  if ((d->flags & PCI_HAS_DEVICE) && d->device != p->device) {
    return false;
  }
  if ((d->flags & PCI_HAS_CLASS) && d->class_code != p->class_code) {
    return false;
  }
  if ((d->flags & PCI_HAS_SUBCLASS) && d->subclass != p->subclass) {
    return false;
  }
  if ((d->flags & PCI_HAS_PROG_IF) && d->prog_if != p->prog_if) {
    return false;
  }
  if (d->flags & PCI_HAS_SUBSYSTEM) {
    int pci;
    if (ERROR_SUCCESS != sa_pci_open(pci_bus, f->bus, f->slot, f->func, &pci)) {
      return false;
    }
    u32 ids;
    err_t e = sa_pci_config_read(pci, PCI_CONFIG_SUBSYSTEM, sizeof(ids), &ids);
    UNUSED(sa_close(pci));
    if (ERROR_SUCCESS != e || d->subsystem != ids >> 16) {
      return false;
    }
  }
  return true;
}

static bool device_find(const struct unit_device *d, size_t *out_index) {
  for (size_t i = 0; i < listings_count; i++) {
    if (listings_claimed[i]) {
      continue;
    }
    if (device_matches(d, &listings[i])) {
      *out_index = i;
      return true;
    }
  }
  return false;
}

// Narrowed to the command register, which is all a driver may write.
static bool device_open(struct sv name, size_t index, int *out_pci) {
  const struct pci_listing *f = &listings[index];
  int pci;
  err_t e;
  if (ERROR_SUCCESS !=
      (e = sa_pci_open(pci_bus, f->bus, f->slot, f->func, &pci))) {
    LOG("'" SV_FMT "': %d:%d open failed: %s (%d)\n", SV_FMT_ARG(name), f->bus,
        f->slot, error_name(e), e);
    return false;
  }
  if (ERROR_SUCCESS != (e = sa_pci_narrow(pci, PCI_WRITE_COMMAND))) {
    LOG("'" SV_FMT "': %d:%d narrow failed: %s (%d)\n", SV_FMT_ARG(name),
        f->bus, f->slot, error_name(e), e);
    UNUSED(sa_close(pci));
    return false;
  }
  *out_pci = pci;
  return true;
}

enum service_state {
  SERVICE_WAITING,
  SERVICE_STARTING,
  SERVICE_RUNNING,
  SERVICE_DEAD,
};

// Where the unit came from, which decides what it may ask for.
enum service_type {
  SERVICE_TYPE_BLOB,
  SERVICE_TYPE_DRIVER,
  SERVICE_TYPE_GENERIC,
};

#define SERVICE_NAME_MAX 64

struct service {
  struct unit u;
  char name[SERVICE_NAME_MAX];
  enum service_type type;
  enum service_state state;
  pid_t pid;
  // The writer of each of u.provides, which is what a consumer is handed.
  int doors[UNIT_MAX_PROVIDES];
};

#define MAX_SERVICES 4096
static struct service *services[MAX_SERVICES];
static size_t service_count = 0;

// A door stays init's. An opened path belongs to the one child it is for.
// od is -1 for an optional requirement nothing provides.
struct service_source {
  int od;
  bool opened;
};

static bool service_run(struct service *s);

static struct service *service_find(struct sv name) {
  for (size_t i = 0; i < service_count; i++) {
    if (sv_eq(name, services[i]->u.name)) {
      return services[i];
    }
  }
  return NULL;
}

// Hardware is for the blob and "/services/drivers/" alone.
static bool service_type_allows(enum service_type type, const struct unit *u) {
  if (SERVICE_TYPE_GENERIC != type) {
    return true;
  }
  if (u->has_device) {
    return false;
  }
  for (size_t i = 0; i < u->n_grants; i++) {
    if (sv_partial_eq(u->grants[i].name, C_TO_SV("/hw/"))) {
      return false;
    }
  }
  return true;
}

static err_t service_add(enum service_type type, const struct unit_vars *vars,
                         struct sv name, struct sv src) {
  if (MAX_SERVICES == service_count) {
    return ERROR_EXHAUSTED;
  }
  if (service_find(name)) {
    return ERROR_FILE_ALREADY_EXISTS;
  }
  struct service *s = malloc(sizeof(struct service));
  if (!s) {
    return ERROR_NO_MEMORY;
  }
  if (!sv_to_c(name, s->name, sizeof(s->name))) {
    free(s);
    return ERROR_INVALID_ARGUMENT;
  }
  if (!unit_parse(C_TO_SV(s->name), src, vars, &s->u)) {
    free(s);
    return ERROR_INVALID_FORMAT;
  }
  if (!service_type_allows(type, &s->u)) {
    free(s);
    return ERROR_PERMISSION_DENIED;
  }
  s->type = type;
  s->state = SERVICE_WAITING;
  s->pid = -1;
  for (size_t i = 0; i < UNIT_MAX_PROVIDES; i++) {
    s->doors[i] = -1;
  }

  services[service_count] = s;
  service_count++;
  return ERROR_SUCCESS;
}

static bool service_find_running(struct sv name, int *out_door) {
  for (size_t i = 0; i < service_count; i++) {
    struct service *s = services[i];
    if (SERVICE_RUNNING != s->state) {
      continue;
    }
    for (size_t j = 0; j < s->u.n_provides; j++) {
      if (sv_eq(name, s->u.provides[j].name)) {
        *out_door = s->doors[j];
        return true;
      }
    }
  }
  return false;
}

static bool service_find_by_source(struct sv name, bool priority,
                                   int *out_door) {
  for (size_t i = 0; i < service_count; i++) {
    struct service *s = services[i];
    struct unit *u = &s->u;
    if (u->priority != priority) {
      continue;
    }
    for (size_t j = 0; j < u->n_provides; j++) {
      if (!sv_eq(name, u->provides[j].name)) {
        continue;
      }
      if (!service_run(s)) {
        break;
      }
      *out_door = s->doors[j];
      return true;
    }
  }
  return false;
}

// A name with a running provider is taken: nothing else is started for it.
static bool service_run_by_source(struct sv name, int *out_door) {
  if (service_find_running(name, out_door)) {
    return true;
  }
  if (service_find_by_source(name, true, out_door)) {
    return true;
  }
  return service_find_by_source(name, false, out_door);
}

// One provider per name: a running one keeps it, and a priority unit that
// can run takes it from one that is not.
static bool service_outranked(struct service *s) {
  struct unit *u = &s->u;
  for (size_t i = 0; i < u->n_provides; i++) {
    int door;
    if (service_find_running(u->provides[i].name, &door)) {
      return true;
    }
    if (u->priority) {
      continue;
    }
    if (service_find_by_source(u->provides[i].name, true, &door)) {
      return true;
    }
  }
  return false;
}

// Services are assumed to answer an open quickly or not at all.
#define SOURCE_OPEN_TIMEOUT_MS 1000

static bool source_open(struct sv name, int door, struct sv path, int flags,
                        struct service_source *out) {
  if (0 == sv_length(path)) {
    out->od = door;
    out->opened = false;
    return true;
  }

  char c_path[PATH_MAX];
  if (!sv_to_c(sv_skip_chars(path, "/"), c_path, sizeof(c_path))) {
    LOG("'" SV_FMT ":" SV_FMT "': path too long\n", SV_FMT_ARG(name),
        SV_FMT_ARG(path));
    return false;
  }
  int reply_od;
  int connection;
  err_t e;
  if (ERROR_SUCCESS !=
      (e = open_async_on_status(door, c_path, flags, &reply_od, &connection))) {
    LOG("'" SV_FMT ":" SV_FMT "': open failed: %s (%d)\n", SV_FMT_ARG(name),
        SV_FMT_ARG(path), error_name(e), e);
    return false;
  }
  u64 deadline = uptime_ms() + SOURCE_OPEN_TIMEOUT_MS;
  for (;;) {
    int od;
    int done = open_result_poll(reply_od, connection, &od);
    if (0 == done) {
      if (uptime_ms() >= deadline) {
        UNUSED(sa_close(reply_od));
        UNUSED(sa_close(connection));
        LOG("'" SV_FMT ":" SV_FMT "': no answer in %d ms\n", SV_FMT_ARG(name),
            SV_FMT_ARG(path), SOURCE_OPEN_TIMEOUT_MS);
        return false;
      }
      msleep(1);
      continue;
    }
    if (-1 == od) {
      LOG("'" SV_FMT ":" SV_FMT "': open failed: %s (errno %d)\n",
          SV_FMT_ARG(name), SV_FMT_ARG(path), strerror(errno), errno);
      return false;
    }
    out->od = od;
    out->opened = true;
    return true;
  }
}

static void service_close_sources(const struct service_source *sources,
                                  size_t count) {
  for (size_t i = 0; i < count; i++) {
    if (sources[i].opened) {
      UNUSED(sa_close(sources[i].od));
    }
  }
}

static bool service_resolve_requires(struct service *s,
                                     struct service_source *sources) {
  struct unit *u = &s->u;
  for (size_t i = 0; i < u->n_required; i++) {
    struct unit_requires *r = &u->required[i];
    int flags = r->read_only ? O_RDONLY : O_RDWR;
    bool got_source = false;
    for (size_t j = 0; j < r->n_sources; j++) {
      int door;
      if (!service_run_by_source(r->sources[j].name, &door)) {
        continue;
      }
      if (!source_open(r->sources[j].name, door, r->sources[j].path, flags,
                       &sources[i])) {
        continue;
      }
      got_source = true;
      break;
    }
    if (got_source) {
      continue;
    }
    LOG("'" SV_FMT "': nothing to mount at '" SV_FMT "'\n", SV_FMT_ARG(u->name),
        SV_FMT_ARG(r->local_name));
    if (!r->optional) {
      service_close_sources(sources, i);
      return false;
    }
    sources[i].od = -1;
    sources[i].opened = false;
  }
  return true;
}

// A grant is one of init's own mounts. -1 for an optional one init lacks.
static bool service_resolve_grants(struct service *s, int *grants) {
  struct unit *u = &s->u;
  for (size_t i = 0; i < u->n_grants; i++) {
    struct unit_grant *g = &u->grants[i];
    grants[i] = -1;
    char path[MOUNT_PREFIX_MAX];
    if (!sv_to_c(g->name, path, sizeof(path))) {
      LOG("'" SV_FMT "': grant name too long\n", SV_FMT_ARG(u->name));
      return false;
    }
    if (mount_find(path, &grants[i])) {
      continue;
    }
    if (!g->optional) {
      LOG("'" SV_FMT "': no '%s' to grant\n", SV_FMT_ARG(u->name), path);
      return false;
    }
  }
  return true;
}

// -1 for "memory = root": the child keeps init's own allocator.
static bool service_allocator(struct service *s, int *out_allocator) {
  struct unit_memory *m = &s->u.memory;
  *out_allocator = -1;
  if (UNIT_MEMORY_TYPE_ROOT == m->type) {
    return true;
  }
  u64 tier = ALLOC_TIER_BEST_EFFORT;
  if (UNIT_MEMORY_TYPE_RESERVED == m->type) {
    tier = ALLOC_TIER_RESERVED;
  }
  err_t e;
  if (ERROR_SUCCESS != (e = sa_alloc_mint(sa_default_allocator(), tier,
                                          m->resident_frames, out_allocator))) {
    LOG("'" SV_FMT "': could not mint its allocator: %s (%d)\n",
        SV_FMT_ARG(s->u.name), error_name(e), e);
    return false;
  }
  return true;
}

static bool service_mount(struct sandbox *sandbox, struct sv local_name, int od,
                          int flags) {
  char path[MOUNT_PREFIX_MAX];
  if (!sv_to_c(local_name, path, sizeof(path))) {
    return false;
  }
  return -1 != sandbox_add_mount(sandbox, path, od, flags);
}

// Exactly what the unit names, and ods 1 and 2.
static bool service_sandbox(struct service *s, struct sandbox *sandbox,
                            int allocator, int pci, const int *readers,
                            const struct service_source *sources,
                            const int *grants) {
  struct unit *u = &s->u;
  sandbox_init(sandbox);
  sandbox_keep_od(sandbox, 1);
  sandbox_keep_od(sandbox, 2);
  if (-1 == allocator) {
    if (-1 == sandbox_keep_allocator(sandbox)) {
      return false;
    }
  } else {
    if (-1 == sandbox_add_mount(sandbox, "/mem/self", allocator, O_RDWR)) {
      return false;
    }
  }
  if (u->has_device) {
    if (!service_mount(sandbox, u->device.local_name, pci, O_RDWR)) {
      return false;
    }
  }
  for (size_t i = 0; i < u->n_provides; i++) {
    if (!service_mount(sandbox, u->provides[i].local_name, readers[i],
                       O_RDWR)) {
      return false;
    }
  }
  for (size_t i = 0; i < u->n_required; i++) {
    if (-1 == sources[i].od) {
      continue;
    }
    int flags = u->required[i].read_only ? O_RDONLY : O_RDWR;
    if (!service_mount(sandbox, u->required[i].local_name, sources[i].od,
                       flags)) {
      return false;
    }
  }
  for (size_t i = 0; i < u->n_grants; i++) {
    if (-1 == grants[i]) {
      continue;
    }
    if (!service_mount(sandbox, u->grants[i].local_name, grants[i], O_RDWR)) {
      return false;
    }
  }
  return true;
}

__attribute__((noreturn)) static void
service_exec(struct unit *u, char *binary, const void *blob, size_t blob_size,
             const struct sandbox *sandbox) {
  char *argv[UNIT_EXEC_MAX_ARGS + 2];
  argv[0] = binary;
  for (size_t i = 0; i < u->exec.n_args; i++) {
    argv[i + 1] = SV_TO_C(u->exec.args[i]);
  }
  argv[u->exec.n_args + 1] = NULL;

  if (u->exec.from_blob) {
    exec_mem_sandboxed(blob, blob_size, argv, sandbox);
  } else {
    // Fetched through init's "/", which the sandbox does not pass on.
    execv_sandboxed(binary, argv, sandbox);
  }
  LOG("'" SV_FMT "': exec failed: %s (errno %d)\n", SV_FMT_ARG(u->name),
      strerror(errno), errno);
  exit(1);
}

static bool service_spawn(struct service *s, int pci,
                          const struct service_source *sources,
                          const int *grants) {
  struct unit *u = &s->u;

  char binary[PATH_MAX];
  if (!sv_to_c(u->exec.binary, binary, sizeof(binary))) {
    LOG("'" SV_FMT "': binary name too long\n", SV_FMT_ARG(u->name));
    return false;
  }
  const void *blob = NULL;
  size_t blob_size = 0;
  if (u->exec.from_blob) {
    if (!blob_find(binary, &blob, &blob_size)) {
      LOG("'" SV_FMT "': '%s' not in the blob\n", SV_FMT_ARG(u->name), binary);
      return false;
    }
  }

  int allocator;
  if (!service_allocator(s, &allocator)) {
    return false;
  }

  int readers[UNIT_MAX_PROVIDES];
  size_t n_channels = 0;
  pid_t pid;
  err_t e;
  for (; n_channels < u->n_provides; n_channels++) {
    if (ERROR_SUCCESS !=
        (e = sa_channel(&readers[n_channels], &s->doors[n_channels]))) {
      LOG("'" SV_FMT "': channel failed: %s (%d)\n", SV_FMT_ARG(u->name),
          error_name(e), e);
      goto err_service_spawn;
    }
  }

  pid = fork();
  if (-1 == pid) {
    LOG("'" SV_FMT "': fork() failed: %s (errno %d)\n", SV_FMT_ARG(u->name),
        strerror(errno), errno);
    goto err_service_spawn;
  }

  if (0 == pid) {
    struct sandbox sandbox;
    if (!service_sandbox(s, &sandbox, allocator, pci, readers, sources,
                         grants)) {
      LOG("'" SV_FMT "': could not build its mount table\n",
          SV_FMT_ARG(u->name));
      exit(1);
    }
    service_exec(u, binary, blob, blob_size, &sandbox);
  }

  // The child holds the only reader now, so opens fail once it dies.
  for (size_t i = 0; i < n_channels; i++) {
    UNUSED(sa_close(readers[i]));
  }
  UNUSED(sa_close(allocator));
  s->pid = pid;
  LOG("started '" SV_FMT "', pid=%d\n", SV_FMT_ARG(u->name), pid);
  return true;
err_service_spawn:
  for (size_t i = 0; i < n_channels; i++) {
    UNUSED(sa_close(readers[i]));
    UNUSED(sa_close(s->doors[i]));
    s->doors[i] = -1;
  }
  UNUSED(sa_close(allocator));
  return false;
}

static bool service_start(struct service *s) {
  struct unit *u = &s->u;

  // Before the requirements, so absent hardware starts nothing.
  size_t function = 0;
  if (u->has_device) {
    if (!device_find(&u->device, &function)) {
      LOG("'" SV_FMT "': no matching device\n", SV_FMT_ARG(u->name));
      return false;
    }
  }

  if (service_outranked(s)) {
    LOG("'" SV_FMT "': what it provides is already provided\n",
        SV_FMT_ARG(u->name));
    return false;
  }

  struct service_source sources[UNIT_MAX_REQUIRES];
  if (!service_resolve_requires(s, sources)) {
    return false;
  }

  int grants[UNIT_MAX_GRANTS];
  int pci = -1;
  if (!service_resolve_grants(s, grants)) {
    goto err_service_start;
  }

  if (u->has_device) {
    if (!device_open(u->name, function, &pci)) {
      goto err_service_start;
    }
  }

  if (!service_spawn(s, pci, sources, grants)) {
    goto err_service_start;
  }

  if (u->has_device) {
    listings_claimed[function] = true;
  }

  UNUSED(sa_close(pci));
  service_close_sources(sources, u->n_required);
  return true;
err_service_start:
  UNUSED(sa_close(pci));
  service_close_sources(sources, u->n_required);
  return false;
}

static bool service_run(struct service *s) {
  switch (s->state) {
  case SERVICE_RUNNING:
    return true;
  case SERVICE_DEAD:
    return false;
  case SERVICE_STARTING:
    LOG("'" SV_FMT "': requirement cycle\n", SV_FMT_ARG(s->u.name));
    return false;
  case SERVICE_WAITING:
    break;
  }
  s->state = SERVICE_STARTING;
  if (!service_start(s)) {
    s->state = SERVICE_DEAD;
    return false;
  }
  s->state = SERVICE_RUNNING;
  return true;
}

static void run_pass(void) {
  for (size_t i = 0; i < service_count; i++) {
    service_run(services[i]);
  }
}

static void service_load(enum service_type type, const struct unit_vars *vars,
                         struct sv name, struct sv src, const char *origin) {
  err_t e;
  if (ERROR_SUCCESS != (e = service_add(type, vars, name, src))) {
    LOG("'%s' not loaded: %s (%d)\n", origin, error_name(e), e);
  }
}

// The units needed to reach the disk, packed beside their binaries.
static void services_load_blob(const struct unit_vars *vars) {
  static const char *names[] = {"ahcid", "ext2fsd", "usbd", "virtio_blockd"};
  for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
    char entry[SERVICE_NAME_MAX + 8];
    snprintf(entry, sizeof(entry), "%s.unit", names[i]);
    const void *address;
    size_t size;
    if (!blob_find(entry, &address, &size)) {
      LOG("'%s' not in the blob\n", entry);
      continue;
    }
    service_load(SERVICE_TYPE_BLOB, vars, C_TO_SV(names[i]),
                 sv_init(address, size), entry);
  }
}

static void service_load_file(enum service_type type,
                              const struct unit_vars *vars,
                              const char *directory, const char *name) {
  char path[PATH_MAX];
  int length = snprintf(path, sizeof(path), "%s/%s/unit", directory, name);
  if (length < 0 || (size_t)length >= sizeof(path)) {
    LOG("'%s/%s': path too long\n", directory, name);
    return;
  }
  int fd = open(path, O_RDONLY);
  if (-1 == fd) {
    LOG("'%s': %s (errno %d)\n", path, strerror(errno), errno);
    return;
  }

  // One byte over the limit, so unit_parse() sees an oversized file as one.
  char src[UNIT_BUFFER_SIZE + 1];
  size_t size = 0;
  while (size < sizeof(src)) {
    ssize_t n = read(fd, src + size, sizeof(src) - size);
    if (n < 0) {
      LOG("'%s': read failed: %s (errno %d)\n", path, strerror(errno), errno);
      close(fd);
      return;
    }
    if (0 == n) {
      break;
    }
    size += (size_t)n;
  }
  close(fd);

  service_load(type, vars, C_TO_SV(name), sv_init(src, size), path);
}

// Every subdirectory is one service, named after it.
static void services_load(enum service_type type, const struct unit_vars *vars,
                          const char *directory) {
  DIR *d = opendir(directory);
  if (!d) {
    LOG("'%s': %s (errno %d)\n", directory, strerror(errno), errno);
    return;
  }
  for (;;) {
    struct dirent *entry = readdir(d);
    if (!entry) {
      break;
    }
    if ('.' == entry->d_name[0]) {
      continue;
    }
    service_load_file(type, vars, directory, entry->d_name);
  }
  closedir(d);
}

// "test" on the command line: the hardware and "/test/unit" with whatever it
// requires, in place of every other generic unit. `args` follow the unit's
// own.
static void test_start(const struct unit_vars *vars, char **args, int count) {
  service_load_file(SERVICE_TYPE_GENERIC, vars, "", "test");
  services_load(SERVICE_TYPE_GENERIC, vars, "/services/generic");
  struct service *test = service_find(C_TO_SV("test"));
  if (!test) {
    LOG("no test unit to run\n");
    return;
  }
  struct unit_exec *exec = &test->u.exec;
  for (int i = 0; i < count; i++) {
    if (UNIT_EXEC_MAX_ARGS == exec->n_args) {
      LOG("more than %d test arguments, ignoring '%s' onwards\n",
          UNIT_EXEC_MAX_ARGS, args[i]);
      break;
    }
    exec->args[exec->n_args] = C_TO_SV(args[i]);
    exec->n_args++;
  }

  for (size_t i = 0; i < service_count; i++) {
    if (SERVICE_TYPE_GENERIC != services[i]->type) {
      service_run(services[i]);
    }
  }
  service_run(test);
}

// Init's own "/": where units are read from and binaries fetched from. No
// service inherits it.
static bool root_mount(void) {
  struct sv name = C_TO_SV("root");
  int door;
  if (!service_run_by_source(name, &door)) {
    LOG("nothing provides 'root'\n");
    return false;
  }
  struct service_source root;
  if (!source_open(name, door, C_TO_SV("/"), O_RDONLY, &root)) {
    return false;
  }
  if (-1 == mount_table_add_flags("/", root.od, O_RDONLY)) {
    LOG("could not mount \"/\": %s (errno %d)\n", strerror(errno), errno);
    UNUSED(sa_close(root.od));
    return false;
  }
  return true;
}

// What a unit names as "/proc/init": init itself, inspectable and no more.
static void self_mount(void) {
  int full;
  err_t e;
  if (ERROR_SUCCESS != (e = sa_process_self(&full))) {
    LOG("could not get a handle to init: %s (%d)\n", error_name(e), e);
    return;
  }
  int self;
  e = sa_process_mint(full, PROCESS_RIGHT_INSPECT, &self);
  UNUSED(sa_close(full));
  if (ERROR_SUCCESS != e) {
    LOG("could not narrow init's handle: %s (%d)\n", error_name(e), e);
    return;
  }
  mount_table_add("/proc/init", self);
}

static void service_reaped(pid_t pid, uint8_t code) {
  for (size_t i = 0; i < service_count; i++) {
    struct service *s = services[i];
    if (pid != s->pid) {
      continue;
    }
    s->pid = -1;
    s->state = SERVICE_DEAD;
    LOG("'" SV_FMT "' exited, pid=%d code=%d\n", SV_FMT_ARG(s->u.name),
        (int)pid, (int)code);
    return;
  }
  LOG("reaped pid %d (exit code %d)\n", (int)pid, (int)code);
}

// Never exits: task_exit() re-parents orphans to init, the only reaper.
__attribute__((noreturn)) static void services_reap_forever(void) {
  for (;;) {
    uint8_t code;
    pid_t pid;
    // nohang: a blocking waitod(-1) yields in a loop instead of parking.
    if (ERROR_SUCCESS != waitod_nohang(-1, &code, &pid)) {
      msleep(1000);
      continue;
    }
    service_reaped(pid, code);
  }
}

int main(int argc, char **argv) {
  if (!devices_list()) {
    return 1;
  }

  // A unit's "$root": the comma-separated list after "root=" on the command
  // line.
  struct unit_var root = {C_TO_SV("root"), C_TO_SV("ahci")};
  char **test_args = NULL;
  int test_arg_count = -1;
  for (int i = 1; i < argc; i++) {
    struct sv argument = C_TO_SV(argv[i]);
    if (sv_eq(argument, C_TO_SV("test"))) {
      test_args = &argv[i + 1];
      test_arg_count = argc - i - 1;
      break;
    }
    if (sv_try_eat(argument, &argument, C_TO_SV("root="))) {
      root.value = argument;
    }
  }
  struct unit_vars vars = {1, &root};

  self_mount();
  services_load_blob(&vars);
  run_pass();
  if (!root_mount()) {
    services_reap_forever();
  }
  services_load(SERVICE_TYPE_DRIVER, &vars, "/services/drivers");
  if (test_arg_count >= 0) {
    test_start(&vars, test_args, test_arg_count);
  } else {
    services_load(SERVICE_TYPE_GENERIC, &vars, "/services/generic");
    run_pass();
  }
  services_reap_forever();
}
