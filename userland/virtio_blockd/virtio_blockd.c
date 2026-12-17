// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
// virtio-blk driver: one disk, one queue, no optional features. A read is
// answered when the device's interrupt reports it done. A write is waited
// for before the next request is taken, so writes reach the disk in the
// order they were sent and a read sent after a write sees it.
//
// A read of whole sectors into a client's buffer the device can reach goes
// straight into that buffer. Every other read, and every write, goes
// through a bounce slot of our own and is copied.
#include <errno.h>
#include <log.h>
#include <mount_table.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdlib.h>
#include <string.h>
#include <sys/irq.h>
#include <typedefs.h>
#include <unistd.h>

#include "../libfsserver/fsserver.h"
#include "../libpci/pci_client.h"
#include "../libvirtio/virtio.h"

#define LOG(fmt, ...) logmsg("virtio_blockd", fmt, ##__VA_ARGS__)

// What a request's sector number and length count in, whatever the disk's
// own block size is (virtio 1.1 5.2.6).
#define SECTOR_SIZE 512
// The most sectors one request carries. A longer read or write is answered
// short.
#define REQUEST_SECTORS 512
#define REQUEST_BYTES (REQUEST_SECTORS * SECTOR_SIZE)

// A request is this header, then its sectors, then one status byte the
// device writes (virtio 1.1 5.2.6).
struct virtio_blk_req {
  le32 type;
  le32 reserved;
  le64 sector;
};
#define VIRTIO_BLK_T_IN 0  // read
#define VIRTIO_BLK_T_OUT 1 // write
#define VIRTIO_BLK_S_OK 0

// A request is a chain of descriptors: one for the header, one per run of
// memory its sectors go to or come from, and one for the status byte.
//
// The most runs a read straight into a client's buffer is split into: a
// page each, for a buffer no two of whose pages the device reaches one after
// another. A read that needs more goes through a bounce slot.
#define DIRECT_DESCRIPTORS_MAX (REQUEST_BYTES / 4096)
// The queue is as long as the device makes it, up to this many descriptors:
// requests[] and struct request_memory have an entry per descriptor.
#define QUEUE_SIZE_MAX 256
// Where a read that cannot go straight into the client's buffer lands, and
// where a write's bytes are copied for the device to read. Each holds a
// whole request's sectors.
#define BOUNCE_SLOTS 8

static struct pci_device device;
static struct virtio_ctx v_ctx;
static struct virtq_ctx queue;
static bool queue_pushed;

// Every request's header and status byte, indexed by the id of the request's
// first descriptor.
struct request_memory {
  struct virtio_blk_req header[QUEUE_SIZE_MAX];
  u8 status[QUEUE_SIZE_MAX];
};
static struct pci_dma request_dma;
static struct request_memory *request_memory;

static struct pci_dma bounce[BOUNCE_SLOTS];
static bool bounce_busy[BOUNCE_SLOTS];

// Indexed by the id of a request's first descriptor. `request` is NULL
// while that descriptor begins no request.
struct block_request {
  struct fs_server_request *request;
  u32 type;
  // The bounce slot the sectors go through, -1 for a read the device makes
  // straight into the client's buffer.
  int slot;
  // A read through a slot: where the bytes asked for begin in it.
  size_t sector_offset;
  // The bytes `request` is answered with (read) or wrote.
  size_t byte_count;
};
static struct block_request requests[QUEUE_SIZE_MAX];

// A run of memory the device reaches in one piece.
struct segment {
  u64 address;
  u32 length;
};

// A client's buffer the device reaches itself: addresses[i] is where it
// reaches page i.
struct direct_buffer {
  int map;
  u64 pages;
  u64 addresses[];
};

static void *virtio_blockd_buffer_attached(int shm, size_t length) {
  u64 pages = ((u64)length + 4095) / 4096;
  struct direct_buffer *b =
      malloc(sizeof(*b) + pages * sizeof(b->addresses[0]));
  if (!b) {
    return NULL;
  }
  // A buffer the device cannot reach is read into through a bounce slot.
  if (ERROR_SUCCESS != sa_pci_dma_map(device.od, shm, 0, length,
                                      PCI_DMA_LIMIT_64BIT, &b->map,
                                      b->addresses, pages)) {
    free(b);
    return NULL;
  }
  b->pages = pages;
  return b;
}

static void virtio_blockd_buffer_detached(void *ctx) {
  struct direct_buffer *b = ctx;
  UNUSED(sa_close(b->map));
  free(b);
}

// Adds [offset, offset + length) of the client's buffer to `segments`, one
// per run of pages the device reaches one after another. False if that
// takes more than DIRECT_DESCRIPTORS_MAX.
static bool segments_add(const struct direct_buffer *b, u64 offset, u64 length,
                         struct segment *segments, u32 *n) {
  for (; length > 0;) {
    u64 page = offset / 4096;
    u64 address = b->addresses[page] + offset % 4096;
    u64 run = 4096 - offset % 4096;
    for (; run < length && page + 1 < b->pages &&
           b->addresses[page + 1] == b->addresses[page] + 4096;) {
      page++;
      run += 4096;
    }
    if (run > length) {
      run = length;
    }
    if (DIRECT_DESCRIPTORS_MAX == *n) {
      return false;
    }
    segments[*n] = (struct segment){.address = address, .length = (u32)run};
    (*n)++;
    offset += run;
    length -= run;
  }
  return true;
}

// The runs of a read of `count` bytes the device makes straight into the
// request's buffer. 0 runs: it cannot, and the read goes through a bounce
// slot.
static u32 segments_direct(const struct fs_server_request *r, size_t count,
                           struct segment *segments) {
  const struct direct_buffer *b = r->buffer_ctx;
  u32 n = 0;
  if (!b) {
    return 0;
  }
  if (!r->ranges) {
    if (!segments_add(b, r->buffer_offset, count, segments, &n)) {
      return 0;
    }
    return n;
  }
  for (size_t i = 0; i < r->range_count && count > 0; i++) {
    u64 length = r->ranges[i].length;
    if (length > count) {
      length = count;
    }
    if (!segments_add(b, r->ranges[i].buffer_offset, length, segments, &n)) {
      return 0;
    }
    count -= length;
  }
  return n;
}

// The first `count` bytes at `src`, into the request's ranges in order: for
// a buffer the device cannot be pointed at.
static void copy_to_ranges(const struct fs_server_request *r, const u8 *src,
                           size_t count) {
  for (size_t i = 0; i < r->range_count && count > 0; i++) {
    size_t n = r->ranges[i].length;
    if (n > count) {
      n = count;
    }
    memcpy((u8 *)r->buf + r->ranges[i].buffer_offset, src, n);
    src += n;
    count -= n;
  }
}

// Frees the chain that begins at descriptor `id`.
static void chain_free(u16 id) {
  bool more;
  do {
    more = queue.desc[id].flags & VIRTQ_DESC_F_NEXT;
    u16 next = queue.desc[id].next;
    // Overwrites desc[id].next.
    virtq_add_free(&queue, id);
    id = next;
  } while (more);
}

// Answers every request the device has finished.
static void requests_complete(void) {
  u16 id;
  u32 length;
  for (; virtq_get_used_chain(&queue, &id, &length);) {
    struct block_request done = requests[id];
    if (!done.request) {
      LOG("device finished descriptor %u, which begins no request\n", id);
      virtio_device_fault(&v_ctx);
    }
    requests[id].request = NULL;

    struct fs_server_request *r = done.request;
    u8 status = request_memory->status[id];
    err_t e = ERROR_SUCCESS;
    if (VIRTIO_BLK_S_OK != status) {
      LOG("request failed: type=%u status=%u\n", done.type, status);
      e = ERROR_GENERIC_TODO;
    } else if (VIRTIO_BLK_T_IN == done.type && -1 != done.slot) {
      // An attached buffer gets the bytes, in one piece or over its ranges;
      // a plain read is answered from the slot, which stays untouched until
      // the completion returns.
      u8 *src = (u8 *)bounce[done.slot].virt + done.sector_offset;
      if (r->ranges) {
        copy_to_ranges(r, src, done.byte_count);
      } else if (r->buf) {
        memcpy(r->buf, src, done.byte_count);
      } else {
        r->buf = src;
      }
    }
    r->length = done.byte_count;
    fs_server_complete(r, e);
    if (-1 != done.slot) {
      bounce_busy[done.slot] = false;
    }
    chain_free(id);
  }
}

static void queue_wait(void) {
  if (queue_pushed) {
    queue_pushed = false;
    virtq_kick(&queue);
  }
  requests_complete();
}

static u16 descriptor_take(void) {
  u16 id;
  // None is free until the device finishes a request.
  for (; !virtq_pop_free(&queue, &id);) {
    queue_wait();
  }
  return id;
}

static int slot_take(void) {
  for (;;) {
    for (int i = 0; i < BOUNCE_SLOTS; i++) {
      if (!bounce_busy[i]) {
        bounce_busy[i] = true;
        return i;
      }
    }
    // None is free until the device finishes a request that holds one.
    queue_wait();
  }
}

// Sends the device one request from `sector` on: a read into the `n` runs
// of `segments`, or a write of what they hold. `slot` is the bounce slot
// they lie in, -1 for none. requests_complete() answers `r` with
// `byte_count` bytes. Returns the request's index in `requests`.
static u16 request_issue(struct fs_server_request *r, u32 type, u64 sector,
                         int slot, const struct segment *segments, u32 n,
                         size_t sector_offset, size_t byte_count) {
  // The whole chain: the header, the runs, the status byte.
  for (; queue.num_free < n + 2;) {
    queue_wait();
  }

  u16 head = descriptor_take();
  request_memory->header[head] =
      (struct virtio_blk_req){.type = type, .sector = sector};
  queue.desc[head] = (struct virtq_desc){
      .addr = request_dma.device_addr +
              offsetof(struct request_memory, header) +
              head * sizeof(struct virtio_blk_req),
      .len = sizeof(struct virtio_blk_req),
      .flags = VIRTQ_DESC_F_NEXT,
  };

  u16 data_flags = VIRTQ_DESC_F_NEXT;
  if (VIRTIO_BLK_T_IN == type) {
    data_flags |= VIRTQ_DESC_F_WRITE;
  }
  u16 previous = head;
  for (u32 i = 0; i < n; i++) {
    u16 id = descriptor_take();
    queue.desc[previous].next = id;
    queue.desc[id] = (struct virtq_desc){
        .addr = segments[i].address,
        .len = segments[i].length,
        .flags = data_flags,
    };
    previous = id;
  }

  u16 status = descriptor_take();
  queue.desc[previous].next = status;
  queue.desc[status] = (struct virtq_desc){
      .addr = request_dma.device_addr +
              offsetof(struct request_memory, status) + head,
      .len = 1,
      .flags = VIRTQ_DESC_F_WRITE,
  };

  requests[head] = (struct block_request){
      .request = r,
      .type = type,
      .slot = slot,
      .sector_offset = sector_offset,
      .byte_count = byte_count,
  };
  virtq_push(&queue, head);
  queue_pushed = true;
  return head;
}

// The queue's MSI-X interrupt, or -1 for INTx.
static int queue_irq = -1;
#define VIRTIO_BLOCKD_QUEUE_ENTRY 0

static void virtio_blockd_on_msi(int od) {
  pci_irq_watch(od, virtio_blockd_on_msi);
  // Before the drain: a message raised between the drain and the ack is lost.
  (void)sa_irq_ack(od);
  requests_complete();
}

static void virtio_blockd_on_irq(int od) {
  (void)od;
  // Before the ISR read: the watch is one-shot, and an interrupt that arrives
  // with no listener is lost.
  pci_irq_arm(&device, virtio_blockd_on_irq);

  // Read-to-clear, which deasserts INTx; a request finished after this raises
  // it again.
  (void)*v_ctx.isr_reg;

  requests_complete();
  (void)pci_irq_ack(&device);
}

// Answered by requests_complete() once the device has read the sectors. Also
// a read into several ranges: where the bytes go is settled then.
static err_t virtio_blockd_read(struct fs_server_request *r) {
  u64 sector = r->offset / SECTOR_SIZE;
  size_t sector_offset = r->offset % SECTOR_SIZE;
  size_t count = r->count;
  if (count > REQUEST_BYTES - sector_offset) {
    count = REQUEST_BYTES - sector_offset;
  }
  u32 sectors = (u32)((sector_offset + count + SECTOR_SIZE - 1) / SECTOR_SIZE);
  // Whole sectors only: the device transfers nothing less.
  if (0 == sector_offset && (size_t)sectors * SECTOR_SIZE == count) {
    struct segment segments[DIRECT_DESCRIPTORS_MAX];
    u32 n = segments_direct(r, count, segments);
    if (n > 0) {
      request_issue(r, VIRTIO_BLK_T_IN, sector, -1, segments, n, 0, count);
      return ERROR_COMPLETES_LATER;
    }
  }

  int slot = slot_take();
  struct segment segment = {
      .address = bounce[slot].device_addr,
      .length = sectors * SECTOR_SIZE,
  };
  // A descriptor of no bytes is not one the device takes.
  u32 n = 0;
  if (sectors > 0) {
    n = 1;
  }
  request_issue(r, VIRTIO_BLK_T_IN, sector, slot, &segment, n, sector_offset,
                count);
  return ERROR_COMPLETES_LATER;
}

static err_t virtio_blockd_write(struct fs_server_request *r) {
  // TODO: a write of part of a sector has to read the sector first.
  if (0 != r->offset % SECTOR_SIZE) {
    return ERROR_INVALID_ARGUMENT;
  }
  if (0 != r->count % SECTOR_SIZE) {
    return ERROR_INVALID_ARGUMENT;
  }
  size_t count = r->count;
  if (count > REQUEST_BYTES) {
    count = REQUEST_BYTES;
  }
  int slot = slot_take();
  memcpy(bounce[slot].virt, r->buf, count);
  struct segment segment = {
      .address = bounce[slot].device_addr,
      .length = (u32)count,
  };
  u32 n = 0;
  if (count > 0) {
    n = 1;
  }
  u16 id = request_issue(r, VIRTIO_BLK_T_OUT, r->offset / SECTOR_SIZE, slot,
                         &segment, n, 0, count);
  // Until requests_complete() has answered it.
  for (; requests[id].request;) {
    queue_wait();
  }
  return ERROR_COMPLETES_LATER;
}

static const struct fs_server_ops virtio_blockd_ops = {
    .open = NULL,
    .read = virtio_blockd_read,
    // One request for the whole range, as a read into one piece is.
    .read_bufv = virtio_blockd_read,
    .write = virtio_blockd_write,
    .close = NULL,
    .buffer_attached = virtio_blockd_buffer_attached,
    .buffer_detached = virtio_blockd_buffer_detached,
};

int main(int argc, char **argv) {
  if (argc < 3) {
    LOG("usage: virtio_blockd <pci-path> <serve-path>\n");
    return 1;
  }

  err_t e;
  if (ERROR_SUCCESS != (e = pci_open(&device, argv[1]))) {
    LOG("'%s' not in our mount table: %s (%d)\n", argv[1], error_name(e), e);
    return 1;
  }
  LOG("started for %s\n", argv[1]);

  if (!virtio_init(&v_ctx, &device)) {
    LOG("virtio_init failed\n");
    return 1;
  }
  u64 features;
  if (!virtio_negotiate(&v_ctx, 0, 0, &features)) {
    return 1;
  }

  e = pci_open_msi(&device, VIRTIO_BLOCKD_QUEUE_ENTRY, &queue_irq);
  if (ERROR_SUCCESS == e) {
    // MSI-X is on from here, which turns INTx off: no falling back.
    if (!virtq_set_msix_entry(&v_ctx, 0, VIRTIO_BLOCKD_QUEUE_ENTRY)) {
      LOG("device refused MSI-X entry %d for the queue\n",
          VIRTIO_BLOCKD_QUEUE_ENTRY);
      return 1;
    }
    LOG("queue on MSI-X entry %d\n", VIRTIO_BLOCKD_QUEUE_ENTRY);
  } else if (ERROR_OPERATION_NOT_SUPPORTED != e) {
    LOG("pci_open_msi failed: %s (%d)\n", error_name(e), e);
    return 1;
  }

  virtq_limit_size(&v_ctx, 0, QUEUE_SIZE_MAX);
  if (ERROR_SUCCESS != (e = virtq_init_rings(&v_ctx, 0, &queue))) {
    LOG("queue init failed: %s (%d)\n", error_name(e), e);
    return 1;
  }
  if (queue.queue_size < DIRECT_DESCRIPTORS_MAX + 2) {
    LOG("the device's queue holds %u descriptors, fewer than the %u of a "
        "direct read\n",
        (unsigned)queue.queue_size, DIRECT_DESCRIPTORS_MAX + 2);
    return 1;
  }
  LOG("queue of %u descriptors\n", (unsigned)queue.queue_size);

  if (ERROR_SUCCESS != (e = pci_dma_alloc(&device, sizeof(*request_memory),
                                          PCI_DMA_LIMIT_64BIT, &request_dma))) {
    LOG("pci_dma_alloc failed: %s (%d)\n", error_name(e), e);
    return 1;
  }
  request_memory = request_dma.virt;
  for (int i = 0; i < BOUNCE_SLOTS; i++) {
    if (ERROR_SUCCESS != (e = pci_dma_alloc(&device, REQUEST_BYTES,
                                            PCI_DMA_LIMIT_64BIT, &bounce[i]))) {
      LOG("pci_dma_alloc failed: %s (%d)\n", error_name(e), e);
      return 1;
    }
  }

  // Before the queue's interrupts are enabled: an unhandled INTx line stays
  // asserted.
  if (-1 == queue_irq) {
    if (ERROR_SUCCESS != (e = pci_open_interrupt(&device, NULL))) {
      LOG("failed to subscribe to interrupt: %s (%d)\n", error_name(e), e);
      return 1;
    }
  }
  virtio_driver_ok(&v_ctx);

  int serve_reader;
  if (-1 == mount_table_resolve(argv[2], &serve_reader, NULL)) {
    LOG("'%s' not in our mount table: %s (errno %d)\n", argv[2],
        strerror(errno), errno);
    return 1;
  }
  LOG("serving '%s'\n", argv[2]);

  // Watch before enabling, or the first interrupt has no listener.
  if (-1 != queue_irq) {
    pci_irq_watch(queue_irq, virtio_blockd_on_msi);
  } else {
    pci_irq_arm(&device, virtio_blockd_on_irq);
  }
  virtq_set_interrupts(&queue, true);

  int server_channels[] = {serve_reader};
  fs_server_set_offsets(FS_SERVER_OFFSETS_SEEKABLE);
  fs_server_set_transfer_max(REQUEST_BYTES);
  fs_server_set_own_output(FS_OP_READ);
  if (!fs_server_init(server_channels, 1, &virtio_blockd_ops)) {
    LOG("fs_server_init failed\n");
    return 1;
  }
  for (;;) {
    fs_server_wait(-1);
    fs_server_dispatch();
    if (queue_pushed) {
      queue_pushed = false;
      virtq_kick(&queue);
    }
  }
}
