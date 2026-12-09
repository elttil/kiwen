// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <acpi/acpi_host.h>
#include <acpi/acpi_routing.h>
#include <arch/amd64/acpi.h>
#include <log.h>
#include <mmu.h>
#include <multiboot2.h>
#include <pci.h>
#include <string.h>
#include <uacpi/context.h>
#include <uacpi/kernel_api.h>
#include <uacpi/namespace.h>
#include <uacpi/resources.h>
#include <uacpi/uacpi.h>
#include <uacpi/utilities.h>

#define MAX_ROUTES 256

struct route {
  u8 bus;
  u8 device;
  u8 pin;
  struct acpi_irq_route irq;
};

static struct route routes[MAX_ROUTES];
static u32 num_routes;

static void route_add(u8 bus, u8 device, u8 pin, struct acpi_irq_route irq) {
  if (num_routes >= MAX_ROUTES) {
    klog(LOG_WARN, "ACPI: more than %d PCI routes, ignoring %d:%d pin %d",
         MAX_ROUTES, bus, device, pin);
    return;
  }
  routes[num_routes++] = (struct route){bus, device, pin, irq};
}

bool acpi_pci_irq(u8 bus, u8 device, u8 interrupt_pin,
                  struct acpi_irq_route *out) {
  for (u32 i = 0; i < num_routes; i++) {
    if (routes[i].bus == bus && routes[i].device == device &&
        routes[i].pin == interrupt_pin) {
      *out = routes[i].irq;
      return true;
    }
  }
  return false;
}

struct link_lookup {
  u32 index;
  bool found;
  struct acpi_irq_route irq;
};

// A _PRT source index selects one interrupt descriptor in the link's _CRS.
static uacpi_iteration_decision take_link_irq(void *user, uacpi_resource *r) {
  struct link_lookup *l = user;
  u32 num_irqs;
  u32 irq;
  u8 polarity;
  u8 triggering;
  if (UACPI_RESOURCE_TYPE_IRQ == r->type) {
    num_irqs = r->irq.num_irqs;
    irq = num_irqs ? r->irq.irqs[0] : 0;
    polarity = r->irq.polarity;
    triggering = r->irq.triggering;
  } else if (UACPI_RESOURCE_TYPE_EXTENDED_IRQ == r->type) {
    num_irqs = r->extended_irq.num_irqs;
    irq = num_irqs ? r->extended_irq.irqs[0] : 0;
    polarity = r->extended_irq.polarity;
    triggering = r->extended_irq.triggering;
  } else {
    return UACPI_ITERATION_DECISION_CONTINUE;
  }
  if (0 != l->index--) {
    return UACPI_ITERATION_DECISION_CONTINUE;
  }
  if (0 == num_irqs) {
    return UACPI_ITERATION_DECISION_BREAK;
  }
  l->found = true;
  l->irq.gsi = irq;
  l->irq.active_low = UACPI_POLARITY_ACTIVE_LOW == polarity;
  l->irq.level = UACPI_TRIGGERING_LEVEL == triggering;
  return UACPI_ITERATION_DECISION_BREAK;
}

#define MAX_LINKS 32
static struct {
  uacpi_namespace_node *source;
  u32 index;
  struct link_lookup result;
} links[MAX_LINKS];
static u32 num_links;

static struct link_lookup link_irq(uacpi_namespace_node *source, u32 index) {
  for (u32 i = 0; i < num_links; i++) {
    if (links[i].source == source && links[i].index == index) {
      return links[i].result;
    }
  }
  struct link_lookup l = {.index = index};
  uacpi_for_each_device_resource(source, "_CRS", take_link_irq, &l);
  if (num_links < MAX_LINKS) {
    links[num_links].source = source;
    links[num_links].index = index;
    links[num_links].result = l;
    num_links++;
  }
  return l;
}

static void add_prt(uacpi_namespace_node *node, u8 bus);

struct bridge_walk {
  u8 bus;
};

static uacpi_iteration_decision
add_bridge(void *user, uacpi_namespace_node *node, uacpi_u32 depth) {
  (void)depth;
  struct bridge_walk *w = user;
  uacpi_u64 adr;
  if (UACPI_STATUS_OK != uacpi_eval_adr(node, &adr)) {
    return UACPI_ITERATION_DECISION_CONTINUE;
  }
  u8 device = (u8)(adr >> 16);
  u8 function = (u8)adr;
  if (device > 31 || function > 7) {
    return UACPI_ITERATION_DECISION_CONTINUE;
  }
  if (0xFFFF == pci_config_read_at(w->bus, device, function, 0x00, 2)) {
    return UACPI_ITERATION_DECISION_CONTINUE;
  }
  if (1 != (pci_config_read_at(w->bus, device, function, 0x0E, 1) & 0x7F)) {
    return UACPI_ITERATION_DECISION_CONTINUE;
  }
  u8 secondary = (u8)pci_config_read_at(w->bus, device, function, 0x19, 1);
  if (secondary > w->bus) {
    add_prt(node, secondary);
  }
  return UACPI_ITERATION_DECISION_CONTINUE;
}

static void add_prt(uacpi_namespace_node *node, u8 bus) {
  uacpi_pci_routing_table *table;
  if (UACPI_STATUS_OK == uacpi_get_pci_routing_table(node, &table)) {
    for (uacpi_size i = 0; i < table->num_entries; i++) {
      uacpi_pci_routing_table_entry *e = &table->entries[i];
      u8 device = (u8)(e->address >> 16);
      u8 pin = e->pin + 1;
      if (device > 31 || pin > 4) {
        continue;
      }
      if (!e->source) {
        // A GSI directly: a raw PCI line, active-low and level-triggered
        route_add(bus, device, pin,
                  (struct acpi_irq_route){e->index, true, true});
        continue;
      }
      struct link_lookup l = link_irq(e->source, e->index);
      if (l.found) {
        route_add(bus, device, pin, l.irq);
      } else {
        klog(LOG_WARN, "ACPI: %d:%d pin %d has a link with no interrupt", bus,
             device, pin);
      }
    }
    uacpi_free_pci_routing_table(table);
  }

  struct bridge_walk w = {bus};
  uacpi_namespace_for_each_child(node, add_bridge, NULL,
                                 UACPI_OBJECT_DEVICE_BIT, 1, &w);
}

static uacpi_iteration_decision
add_root_bridge(void *user, uacpi_namespace_node *node, uacpi_u32 depth) {
  (void)user;
  (void)depth;
  uacpi_u64 bus = 0;
  uacpi_eval_simple_integer(node, "_BBN", &bus);
  add_prt(node, (u8)bus);
  return UACPI_ITERATION_DECISION_CONTINUE;
}

#define TRY_UACPI(call)                                                        \
  do {                                                                         \
    uacpi_status st_ = (call);                                                 \
    if (UACPI_STATUS_OK != st_) {                                              \
      klog(LOG_WARN, "ACPI: %s: %s", #call, uacpi_status_to_string(st_));      \
      return false;                                                            \
    }                                                                          \
  } while (0)

bool acpi_routing_init(struct multiboot_tag *tags, struct object *alloc) {
  paddr_t rsdp;
  if (!acpi_find_rsdp(tags, &rsdp)) {
    klog(LOG_WARN, "ACPI: no RSDP");
    return false;
  }
  acpi_host_init(alloc, rsdp);

  uacpi_context_set_log_level(UACPI_LOG_WARN);

  // Stay in legacy mode: entering ACPI mode hands events like the power
  // button to an SCI handler this kernel does not have.
  TRY_UACPI(uacpi_initialize(UACPI_FLAG_NO_ACPI_MODE));
  TRY_UACPI(uacpi_namespace_load());
  TRY_UACPI(uacpi_namespace_initialize());
  TRY_UACPI(uacpi_set_interrupt_model(UACPI_INTERRUPT_MODEL_IOAPIC));

  TRY_UACPI(uacpi_find_devices("PNP0A03", add_root_bridge, NULL));
  uacpi_kernel_wait_for_work_completion();

  klog(LOG_SUCCESS, "ACPI: %d PCI interrupt routes", (int)num_routes);
  return 0 != num_routes;
}
