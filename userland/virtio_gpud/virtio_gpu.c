// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
#include <log.h>
#include <stdlib.h>
#include <string.h>
#include <sys/irq.h>
#include <sys/kpoll.h>
#include <sys/mman.h>
#include <unistd.h>

#include "virtio_gpu.h"

#define LOG(fmt, ...) logmsg("virtio_gpud", fmt, ##__VA_ARGS__)

#define CONTROLQ_BUFFER_SIZE 4096
#define CONTROLQ_MSIX_ENTRY 0
// A reply that takes longer than this is a device that stopped answering.
#define REPLY_TIMEOUT_MS 1000

static struct pci_device *device;
static struct virtio_ctx v_ctx;
static struct virtq_ctx controlq;

// The controlq's MSI-X interrupt, or the INTx line without MSI-X.
static int irq = -1;
static bool irq_is_msi = false;
// Holds only `irq`, for gpu_wait_for_interrupt() to sleep on.
static int irq_kpoll = -1;

static u64 next_fence_id = 1;

bool gpu_init(struct pci_device *d) {
  device = d;
  if (!virtio_init(&v_ctx, device)) {
    LOG("virtio_init failed\n");
    return false;
  }

  u64 features;
  if (!virtio_negotiate(&v_ctx, 0, 0, &features)) {
    return false;
  }

  err_t e = pci_open_msi(device, CONTROLQ_MSIX_ENTRY, &irq);
  if (ERROR_SUCCESS == e) {
    // MSI-X is on from here, which turns INTx off: no falling back.
    if (!virtq_set_msix_entry(&v_ctx, 0, CONTROLQ_MSIX_ENTRY)) {
      LOG("device refused MSI-X entry %d for controlq\n", CONTROLQ_MSIX_ENTRY);
      return false;
    }
    irq_is_msi = true;
  } else if (ERROR_OPERATION_NOT_SUPPORTED != e) {
    LOG("pci_open_msi failed: %s (%d)\n", error_name(e), e);
    return false;
  }

  if (ERROR_SUCCESS !=
      (e = virtq_init(&v_ctx, 0, &controlq, CONTROLQ_BUFFER_SIZE, 0))) {
    LOG("controlq queue init failed: %s (%d)\n", error_name(e), e);
    return false;
  }

  // Before virtq_set_interrupts() lets the device raise it.
  if (!irq_is_msi) {
    if (ERROR_SUCCESS != (e = pci_open_interrupt(device, &irq))) {
      LOG("failed to subscribe to interrupt: %s (%d)\n", error_name(e), e);
      return false;
    }
  }
  if (ERROR_SUCCESS != (e = sa_kpoll_create(&irq_kpoll))) {
    LOG("kpoll_create failed: %s (%d)\n", error_name(e), e);
    return false;
  }
  struct kevent ev;
  memset(&ev, 0, sizeof(ev));
  ev.od = irq;
  ev.mod = KEVENT_ADD_OD;
  ev.flags = KEVENT_CAN_READ;
  if (ERROR_SUCCESS != (e = kpoll(irq_kpoll, &ev, 1, NULL, 0))) {
    LOG("kpoll(ADD_OD) failed: %s (%d)\n", error_name(e), e);
    return false;
  }
  virtq_set_interrupts(&controlq, true);

  virtio_driver_ok(&v_ctx);
  LOG("controlq on %s\n", irq_is_msi ? "MSI-X" : "INTx");
  return true;
}

// Sleeps until the device raises its interrupt, then acks it.
static void gpu_wait_for_interrupt(void) {
  struct kevent ev;
  memset(&ev, 0, sizeof(ev));
  size_t n = 0;
  err_t e = kpoll(irq_kpoll, &ev, 1, &n, REPLY_TIMEOUT_MS);
  if (ERROR_SUCCESS != e) {
    LOG("kpoll failed: %s (%d)\n", error_name(e), e);
    sa_assert_check(false);
  }
  if (0 == n) {
    LOG("no interrupt within %u ms of a command\n", REPLY_TIMEOUT_MS);
    virtio_device_fault(&v_ctx);
  }

  if (irq_is_msi) {
    // Before the used ring is looked at: a message raised between that and
    // the ack is lost.
    (void)sa_irq_ack(irq);
    return;
  }
  // Read-to-clear, which deasserts INTx.
  (void)*v_ctx.isr_reg;
  (void)pci_irq_ack(device);
}

// Sends one command and waits for its reply, which is copied to `response`.
// The command carries VIRTIO_GPU_FLAG_FENCE, so the device has finished it
// by the time the reply is back. True if the reply's type is `expected`.
static bool gpu_command(void *request, size_t request_length, void *response,
                        size_t response_length, u32 expected) {
  sa_assert_check(request_length <= CONTROLQ_BUFFER_SIZE);
  sa_assert_check(response_length <= CONTROLQ_BUFFER_SIZE);

  struct virtio_gpu_ctrl_hdr *request_header = request;
  request_header->flags |= VIRTIO_GPU_FLAG_FENCE;
  request_header->fence_id = next_fence_id;
  next_fence_id++;

  // At most QUEUED_MAX commands are ever in flight, so the queue always has
  // two free.
  u16 request_id;
  u16 response_id;
  sa_assert_check(virtq_pop_free(&controlq, &request_id));
  sa_assert_check(virtq_pop_free(&controlq, &response_id));

  memcpy(virtq_get_address(&controlq, request_id), request, request_length);
  controlq.desc[request_id].len = request_length;
  controlq.desc[request_id].flags = VIRTQ_DESC_F_NEXT;
  controlq.desc[request_id].next = response_id;

  controlq.desc[response_id].len = response_length;
  controlq.desc[response_id].flags = VIRTQ_DESC_F_WRITE;

  virtq_push(&controlq, request_id);
  virtq_kick(&controlq);

  u16 id;
  u8 *p;
  u32 len;
  // Looked at again after every interrupt: an INTx line can be shared, so
  // one does not have to mean our reply.
  for (; !virtq_get_used(&controlq, &id, &p, &len);) {
    gpu_wait_for_interrupt();
  }
  if (id != request_id) {
    LOG("device used descriptor %u, but %u is the one in flight\n", id,
        request_id);
    virtio_device_fault(&v_ctx);
  }
  if (len < sizeof(struct virtio_gpu_ctrl_hdr)) {
    LOG("device wrote a %u-byte reply\n", len);
    virtio_device_fault(&v_ctx);
  }

  memcpy(response, virtq_get_address(&controlq, response_id), response_length);
  virtq_add_free(&controlq, response_id);
  virtq_add_free(&controlq, request_id);

  struct virtio_gpu_ctrl_hdr *response_header = response;
  if (!(response_header->flags & VIRTIO_GPU_FLAG_FENCE) ||
      response_header->fence_id != request_header->fence_id) {
    LOG("reply to fence %lu is not fenced or names fence %lu\n",
        (unsigned long)request_header->fence_id,
        (unsigned long)response_header->fence_id);
    virtio_device_fault(&v_ctx);
  }
  if (expected != response_header->type) {
    LOG("command 0x%x: got reply 0x%x, expected 0x%x\n", request_header->type,
        response_header->type, expected);
    return false;
  }
  return true;
}

// A command gpu_queue() put in the ring, which gpu_send() sends.
struct queued {
  u16 request_id;
  u16 response_id;
  u32 type; // the request's
  bool used;
};
#define QUEUED_MAX 3
static struct queued queued[QUEUED_MAX];
static u32 n_queued;

// Adds `request`, which is answered with only a header, without telling the
// device.
static void gpu_queue(void *request, size_t request_length) {
  sa_assert_check(request_length <= CONTROLQ_BUFFER_SIZE);
  sa_assert_check(n_queued < QUEUED_MAX);
  struct queued *q = &queued[n_queued];
  sa_assert_check(virtq_pop_free(&controlq, &q->request_id));
  sa_assert_check(virtq_pop_free(&controlq, &q->response_id));

  memcpy(virtq_get_address(&controlq, q->request_id), request, request_length);
  controlq.desc[q->request_id].len = request_length;
  controlq.desc[q->request_id].flags = VIRTQ_DESC_F_NEXT;
  controlq.desc[q->request_id].next = q->response_id;

  controlq.desc[q->response_id].len = sizeof(struct virtio_gpu_ctrl_hdr);
  controlq.desc[q->response_id].flags = VIRTQ_DESC_F_WRITE;

  q->type = ((struct virtio_gpu_ctrl_hdr *)request)->type;
  q->used = false;
  n_queued++;
}

// The queued command whose request is descriptor `id`.
static struct queued *queued_of(u16 id) {
  for (u32 i = 0; i < n_queued; i++) {
    if (queued[i].request_id != id) {
      continue;
    }
    if (queued[i].used) {
      break;
    }
    return &queued[i];
  }
  LOG("device used descriptor %u, which is not in flight\n", id);
  virtio_device_fault(&v_ctx);
}

// Sends what gpu_queue() added with one kick and waits for every reply. Only
// the last command carries VIRTIO_GPU_FLAG_FENCE. True if every reply is
// VIRTIO_GPU_RESP_OK_NODATA.
static bool gpu_send(void) {
  sa_assert_check(n_queued > 0);
  u64 fence_id = next_fence_id;
  next_fence_id++;
  struct virtio_gpu_ctrl_hdr *fenced =
      (struct virtio_gpu_ctrl_hdr *)virtq_get_address(
          &controlq, queued[n_queued - 1].request_id);
  fenced->flags |= VIRTIO_GPU_FLAG_FENCE;
  fenced->fence_id = fence_id;

  for (u32 i = 0; i < n_queued; i++) {
    virtq_push(&controlq, queued[i].request_id);
  }
  virtq_kick(&controlq);

  // Looked at again after every interrupt: an INTx line can be shared, so
  // one does not have to mean our reply.
  for (u32 left = n_queued; left > 0;) {
    u16 id;
    u8 *p;
    u32 len;
    if (!virtq_get_used(&controlq, &id, &p, &len)) {
      gpu_wait_for_interrupt();
      continue;
    }
    struct queued *q = queued_of(id);
    if (len < sizeof(struct virtio_gpu_ctrl_hdr)) {
      LOG("device wrote a %u-byte reply\n", len);
      virtio_device_fault(&v_ctx);
    }
    q->used = true;
    left--;
  }

  u32 count = n_queued;
  n_queued = 0;
  struct virtio_gpu_ctrl_hdr replies[QUEUED_MAX];
  for (u32 i = 0; i < count; i++) {
    memcpy(&replies[i], virtq_get_address(&controlq, queued[i].response_id),
           sizeof(replies[i]));
    virtq_add_free(&controlq, queued[i].response_id);
    virtq_add_free(&controlq, queued[i].request_id);
  }

  struct virtio_gpu_ctrl_hdr *last = &replies[count - 1];
  if (!(last->flags & VIRTIO_GPU_FLAG_FENCE) || last->fence_id != fence_id) {
    LOG("reply to fence %lu is not fenced or names fence %lu\n",
        (unsigned long)fence_id, (unsigned long)last->fence_id);
    virtio_device_fault(&v_ctx);
  }
  for (u32 i = 0; i < count; i++) {
    if (VIRTIO_GPU_RESP_OK_NODATA != replies[i].type) {
      LOG("command 0x%x: got reply 0x%x, expected 0x%x\n", queued[i].type,
          replies[i].type, VIRTIO_GPU_RESP_OK_NODATA);
      return false;
    }
  }
  return true;
}

static bool gpu_command_nodata(void *request, size_t request_length) {
  struct virtio_gpu_ctrl_hdr response;
  return gpu_command(request, request_length, &response, sizeof(response),
                     VIRTIO_GPU_RESP_OK_NODATA);
}

bool gpu_display_size(u32 scanout, u32 *out_width, u32 *out_height) {
  sa_assert_check(scanout < VIRTIO_GPU_MAX_SCANOUTS);
  struct virtio_gpu_ctrl_hdr req = {0};
  req.type = VIRTIO_GPU_CMD_GET_DISPLAY_INFO;

  struct virtio_gpu_resp_display_info resp;
  if (!gpu_command(&req, sizeof(req), &resp, sizeof(resp),
                   VIRTIO_GPU_RESP_OK_DISPLAY_INFO)) {
    return false;
  }
  if (!resp.pmodes[scanout].enabled) {
    LOG("scanout %u is disabled\n", scanout);
    return false;
  }
  *out_width = resp.pmodes[scanout].r.width;
  *out_height = resp.pmodes[scanout].r.height;
  return true;
}

static bool gpu_create_resource(u32 id, u32 width, u32 height) {
  struct virtio_gpu_resource_create_2d req = {0};
  req.hdr.type = VIRTIO_GPU_CMD_RESOURCE_CREATE_2D;
  req.resource_id = id;
  // Byte order B, G, R, X: a little-endian 0xXXRRGGBB.
  req.format = VIRTIO_GPU_FORMAT_B8G8R8X8_UNORM;
  req.width = width;
  req.height = height;
  return gpu_command_nodata(&req, sizeof(req));
}

static bool gpu_attach_backing(u32 id, u64 address, u32 length) {
  struct {
    struct virtio_gpu_resource_attach_backing backing;
    struct virtio_gpu_mem_entry entry;
  } req = {0};
  req.backing.hdr.type = VIRTIO_GPU_CMD_RESOURCE_ATTACH_BACKING;
  req.backing.resource_id = id;
  req.backing.nr_entries = 1;
  req.entry.addr = address;
  req.entry.length = length;
  return gpu_command_nodata(&req, sizeof(req));
}

static void gpu_queue_set_scanout(u32 scanout, u32 id,
                                  struct virtio_gpu_rect r) {
  struct virtio_gpu_set_scanout req = {0};
  req.hdr.type = VIRTIO_GPU_CMD_SET_SCANOUT;
  req.r = r;
  req.scanout_id = scanout;
  req.resource_id = id;
  gpu_queue(&req, sizeof(req));
}

// `offset` is where r's top-left pixel is in the backing.
static void gpu_queue_transfer_to_host(u32 id, struct virtio_gpu_rect r,
                                       u64 offset) {
  struct virtio_gpu_transfer_to_host_2d req = {0};
  req.hdr.type = VIRTIO_GPU_CMD_TRANSFER_TO_HOST_2D;
  req.r = r;
  req.offset = offset;
  req.resource_id = id;
  gpu_queue(&req, sizeof(req));
}

static void gpu_queue_resource_flush(u32 id, struct virtio_gpu_rect r) {
  struct virtio_gpu_resource_flush req = {0};
  req.hdr.type = VIRTIO_GPU_CMD_RESOURCE_FLUSH;
  req.r = r;
  req.resource_id = id;
  gpu_queue(&req, sizeof(req));
}

static bool gpu_resource_unref(u32 id) {
  struct virtio_gpu_resource_unref req = {0};
  req.hdr.type = VIRTIO_GPU_CMD_RESOURCE_UNREF;
  req.resource_id = id;
  return gpu_command_nodata(&req, sizeof(req));
}

static bool rect_empty(struct virtio_gpu_rect r) {
  return 0 == r.width || 0 == r.height;
}

static struct virtio_gpu_rect rect_bounding(struct virtio_gpu_rect a,
                                            struct virtio_gpu_rect b) {
  if (rect_empty(a)) {
    return b;
  }
  if (rect_empty(b)) {
    return a;
  }
  u32 x0 = a.x < b.x ? a.x : b.x;
  u32 y0 = a.y < b.y ? a.y : b.y;
  u32 x1 = a.x + a.width > b.x + b.width ? a.x + a.width : b.x + b.width;
  u32 y1 = a.y + a.height > b.y + b.height ? a.y + a.height : b.y + b.height;
  struct virtio_gpu_rect r = {x0, y0, x1 - x0, y1 - y0};
  return r;
}

void gpu_screen_init(struct gpu_screen *s, u32 scanout, u32 width, u32 height) {
  s->scanout = scanout;
  s->width = width;
  s->height = height;
  s->buffers = NULL;
  s->n_buffers = 0;
}

bool gpu_buffer_create(struct gpu_screen *s, u32 index) {
  if (index >= s->n_buffers) {
    struct gpu_buffer *grown =
        realloc(s->buffers, ((size_t)index + 1) * sizeof(*grown));
    if (!grown) {
      return false;
    }
    for (u32 i = s->n_buffers; i <= index; i++) {
      grown[i].resource = 0;
    }
    s->buffers = grown;
    s->n_buffers = index + 1;
  }
  struct gpu_buffer *b = &s->buffers[index];
  sa_assert_check(0 == b->resource);

  u32 size = s->width * s->height * 4;
  err_t e;
  if (ERROR_SUCCESS !=
      (e = pci_dma_alloc(device, size, PCI_DMA_LIMIT_64BIT, &b->backing))) {
    LOG("backing pci_dma_alloc failed: %s (%d)\n", error_name(e), e);
    return false;
  }
  u32 resource = index + 1;
  if (!gpu_create_resource(resource, s->width, s->height)) {
    goto err_gpu_buffer_create;
  }
  if (!gpu_attach_backing(resource, b->backing.device_addr, size)) {
    if (!gpu_resource_unref(resource)) {
      LOG("resource %u is left on the device\n", resource);
    }
    goto err_gpu_buffer_create;
  }
  b->resource = resource;
  // Nothing is transferred yet.
  struct virtio_gpu_rect full = {0, 0, s->width, s->height};
  b->stale = full;
  return true;
err_gpu_buffer_create:
  UNUSED(sa_munmap(b->backing.virt, b->backing.size));
  sa_close(b->backing.od);
  return false;
}

bool gpu_buffer_destroy(struct gpu_screen *s, u32 index) {
  sa_assert_check(index < s->n_buffers);
  struct gpu_buffer *b = &s->buffers[index];
  sa_assert_check(0 != b->resource);
  if (!gpu_resource_unref(b->resource)) {
    return false;
  }
  UNUSED(sa_munmap(b->backing.virt, b->backing.size));
  b->resource = 0;
  return true;
}

bool gpu_screen_present(struct gpu_screen *s, u32 index,
                        struct virtio_gpu_rect damage) {
  sa_assert_check(index < s->n_buffers);
  struct gpu_buffer *shown = &s->buffers[index];
  sa_assert_check(0 != shown->resource);
  struct virtio_gpu_rect full = {0, 0, s->width, s->height};

  // The spec lets the device run these in any order, and only a fence
  // says a command is done. So technically we can't batch the commands
  // and would have to wait for each one. However, this is incredibly
  // costly, since each command needs its own kick and a wait for its
  // interrupt. And, perhaps because of this massive performance penalty,
  // Linux doesn't care about the spec and sends the commands all at once,
  // and QEMU is nice enough to run them in order.
  //
  // Usually I would eat the cost and follow the spec no matter what, but
  // in this case the performance gains were too good to ignore.
  //
  // In practice this isn't a problem at all, since any device that
  // reorders commands wouldn't work properly on Linux anyway, and is
  // therefore useless. That is, until my OS dominates the wor^H^H^HOS
  // market share and I can finally enforce the pedantic spec compliance
  // that I dream of.
  struct virtio_gpu_rect r = rect_bounding(damage, shown->stale);
  if (!rect_empty(r)) {
    u64 offset = (u64)r.y * s->width * 4 + (u64)r.x * 4;
    gpu_queue_transfer_to_host(shown->resource, r, offset);
  }
  gpu_queue_set_scanout(s->scanout, shown->resource, full);
  if (!rect_empty(damage)) {
    gpu_queue_resource_flush(shown->resource, damage);
  }
  if (!gpu_send()) {
    return false;
  }
  struct virtio_gpu_rect none = {0, 0, 0, 0};
  for (u32 i = 0; i < s->n_buffers; i++) {
    if (0 == s->buffers[i].resource) {
      continue;
    }
    if (i == index) {
      s->buffers[i].stale = none;
    } else {
      s->buffers[i].stale = rect_bounding(s->buffers[i].stale, damage);
    }
  }
  return true;
}
