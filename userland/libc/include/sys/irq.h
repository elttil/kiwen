// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#ifndef SYS_IRQ_H
#define SYS_IRQ_H
#ifdef __cplusplus
extern "C" {
#endif
#include <error.h>
#include <typedefs.h>

// EOIs the line of a sa_pci_open_irq() od and clears its readiness; call it
// once the device's own cause is cleared. ERROR_READ_WOULD_BLOCK if the od
// is not signalling.
err_t sa_irq_ack(int od);

#ifdef __cplusplus
}
#endif
#endif // SYS_IRQ_H
