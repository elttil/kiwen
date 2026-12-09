// SPDX-License-Identifier: 0BSD
// Copyright (C) 2026 Anton Kling <anton@kling.gg>
// AC'97 driver. Both register blocks are I/O BARs, so every register access
// is a syscall: keep them per period, never per sample.

#include <errno.h>
#include <log.h>
#include <mount_table.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/audioproto.h>
#include <sys/io_port.h>
#include <sys/tsc.h>
#include <typedefs.h>
#include <unistd.h>

#include "../libfsserver/fsserver.h"
#include "../libpci/pci_client.h"

#define LOG(fmt, ...) logmsg("ac97d", fmt, ##__VA_ARGS__)

// --- NAM: the mixer/codec register block (BAR0) ---
#define NAM_RESET 0x00
#define NAM_MASTER_VOLUME 0x02
#define NAM_AUX_OUT_VOLUME 0x04
#define NAM_PCM_OUT_VOLUME 0x18
#define NAM_POWERDOWN 0x26
#define NAM_EXT_AUDIO_ID 0x28
#define NAM_EXT_AUDIO_CTRL 0x2A
#define NAM_PCM_FRONT_DAC_RATE 0x2C

// Extended Audio ID / Ctrl bit 0: variable-rate audio. Without it the
// codec is fixed at 48kHz, which is the rate we want anyway.
#define NAM_EXT_VRA (1 << 0)
// Powerdown Ctrl/Status: all four "ready" bits, which have to be set
// before the codec's registers can be trusted.
#define NAM_POWERDOWN_READY 0x000F

// --- NABM: the bus-master register block (BAR1) ---
// Three identical boxes, one per DMA engine; only PCM OUT is used.
#define NABM_PCM_IN_BOX 0x00
#define NABM_PCM_OUT_BOX 0x10
#define NABM_MIC_IN_BOX 0x20
#define NABM_GLOBAL_CONTROL 0x2C
#define NABM_GLOBAL_STATUS 0x30

// Offsets within a box.
#define BOX_BDBAR 0x00 // 32-bit: physical base of the BDL
#define BOX_CIV 0x04   // 8-bit RO: entry currently playing
#define BOX_LVI 0x05   // 8-bit: last entry the card may play
#define BOX_SR 0x06    // 16-bit, write-1-to-clear
#define BOX_PICB 0x08  // 16-bit RO: *samples* left in the current entry
#define BOX_PIV 0x0A   // 8-bit RO
#define BOX_CR 0x0B    // 8-bit control

#define SR_DCH (1 << 0)   // DMA controller halted
#define SR_CELV (1 << 1)  // current equals last valid
#define SR_LVBCI (1 << 2) // last valid buffer completion
#define SR_BCIS (1 << 3)  // buffer completion interrupt status
#define SR_FIFOE (1 << 4) // FIFO error
#define SR_WRITE_CLEAR (SR_LVBCI | SR_BCIS | SR_FIFOE)

#define CR_RPBM (1 << 0)  // run/pause bus master
#define CR_RR (1 << 1)    // reset registers; self-clearing
#define CR_LVBIE (1 << 2) // last-valid-buffer interrupt enable
#define CR_FEIE (1 << 3)  // FIFO error interrupt enable
#define CR_IOCE (1 << 4)  // interrupt on completion enable

// Global Control bit 1 de-asserts the AC-link cold reset. Bit 0 is the
// interrupt enable, left clear: pacing is by timer.
#define GC_COLD_RESET (1 << 1)
#define GC_INTERRUPT_ENABLE (1 << 0)
// Global Status bit 8: primary codec ready.
#define GS_PRIMARY_CODEC_READY (1 << 8)

// A BDL entry. The length field counts samples, not frames, and the
// top two bits of the second dword are the interrupt-on-completion and
// buffer-underrun-policy flags.
struct bdl_entry {
  u32 address;
  u32 control;
};
#define BDL_LENGTH_MASK 0xFFFF
#define BDL_IOC (1u << 31)

#define PERIOD_BYTES (AUDIO_PERIOD_FRAMES * AUDIO_BYTES_PER_FRAME)
#define PERIOD_SAMPLES (AUDIO_PERIOD_FRAMES * AUDIO_CHANNELS)

// Queued periods needed before the engine starts, or the card runs dry at once.
#define START_THRESHOLD_PERIODS 4

static struct pci_device device;
static int nam = 0;
static int nabm = 0;

static struct audio_region *region;
static int region_od = -1;
static struct bdl_entry *bdl;

// The stream's one client connection, or -1. One DMA engine means one
// stream; a second opener would be writing the same ring as the first.
static int stream_conn = -1;

static bool engine_running;
// Laps cannot come from write_pos: mod ring_frames a full ring and an empty
// one look alike.
static u8 last_civ;
static u64 civ_laps;
static u64 last_read_pos;
static u8 last_lvi_written;

// --- register access ---

static u16 nam_read(u16 off) {
  u64 v = 0;
  err_t e;
  if (ERROR_SUCCESS != (e = sa_io_port_read_at(nam, off, 2, &v))) {
    LOG("nam read %02x failed: %s (%d)\n", off, error_name(e), e);
    return 0xFFFF;
  }
  return (u16)v;
}

static void nam_write(u16 off, u16 v) {
  err_t e;
  if (ERROR_SUCCESS != (e = sa_io_port_write_at(nam, off, 2, v))) {
    LOG("nam write %02x failed: %s (%d)\n", off, error_name(e), e);
  }
}

static u8 nabm_read8(u16 off) {
  u64 v = 0;
  err_t e;
  if (ERROR_SUCCESS != (e = sa_io_port_read_at(nabm, off, 1, &v))) {
    LOG("nabm read8 %02x failed: %s (%d)\n", off, error_name(e), e);
    return 0xFF;
  }
  return (u8)v;
}

static u16 nabm_read16(u16 off) {
  u64 v = 0;
  err_t e;
  if (ERROR_SUCCESS != (e = sa_io_port_read_at(nabm, off, 2, &v))) {
    LOG("nabm read16 %02x failed: %s (%d)\n", off, error_name(e), e);
    return 0xFFFF;
  }
  return (u16)v;
}

static u32 nabm_read32(u16 off) {
  u64 v = 0;
  err_t e;
  if (ERROR_SUCCESS != (e = sa_io_port_read_at(nabm, off, 4, &v))) {
    LOG("nabm read32 %02x failed: %s (%d)\n", off, error_name(e), e);
    return 0xFFFFFFFF;
  }
  return (u32)v;
}

static void nabm_write8(u16 off, u8 v) {
  err_t e;
  if (ERROR_SUCCESS != (e = sa_io_port_write_at(nabm, off, 1, v))) {
    LOG("nabm write8 %02x failed: %s (%d)\n", off, error_name(e), e);
  }
}

static void nabm_write16(u16 off, u16 v) {
  err_t e;
  if (ERROR_SUCCESS != (e = sa_io_port_write_at(nabm, off, 2, v))) {
    LOG("nabm write16 %02x failed: %s (%d)\n", off, error_name(e), e);
  }
}

static void nabm_write32(u16 off, u32 v) {
  err_t e;
  if (ERROR_SUCCESS != (e = sa_io_port_write_at(nabm, off, 4, v))) {
    LOG("nabm write32 %02x failed: %s (%d)\n", off, error_name(e), e);
  }
}

static u64 now_us(void) {
  u64 mhz = tsc_mhz_cached();
  return mhz ? rdtsc_cycles() / mhz : 0;
}

// --- bring-up ---

// Entry i always maps period i of the ring, so the BDL is never rewritten:
// LVI alone says what the card may play.
static void bdl_build(u64 samples_physical) {
  for (int i = 0; i < AUDIO_PERIODS; i++) {
    bdl[i].address = (u32)(samples_physical + (u64)i * PERIOD_BYTES);
    bdl[i].control = PERIOD_SAMPLES & BDL_LENGTH_MASK;
  }
}

// Without the codec reset and readiness wait, NAM writes race the codec
// coming up and the volume registers keep whatever they had.
static bool codec_init(void) {
  nabm_write32(NABM_GLOBAL_CONTROL, GC_COLD_RESET);

  bool ready = false;
  for (int i = 0; i < 1000; i++) {
    if (nabm_read32(NABM_GLOBAL_STATUS) & GS_PRIMARY_CODEC_READY) {
      ready = true;
      break;
    }
    msleep(1);
  }
  if (!ready) {
    LOG("primary codec never reported ready (status=%08x)\n",
        nabm_read32(NABM_GLOBAL_STATUS));
    return false;
  }

  nam_write(NAM_RESET, 1); // any write resets every NAM register

  for (int i = 0; i < 1000; i++) {
    if (NAM_POWERDOWN_READY ==
        (nam_read(NAM_POWERDOWN) & NAM_POWERDOWN_READY)) {
      break;
    }
    msleep(1);
  }

  // 0dB and unmuted on every DAC output: any attenuation breaks byte-exact
  // capture comparison.
  nam_write(NAM_MASTER_VOLUME, 0x0000);
  nam_write(NAM_AUX_OUT_VOLUME, 0x0000);
  nam_write(NAM_PCM_OUT_VOLUME, 0x0000);

  u16 ext_id = nam_read(NAM_EXT_AUDIO_ID);
  if (ext_id & NAM_EXT_VRA) {
    nam_write(NAM_EXT_AUDIO_CTRL, nam_read(NAM_EXT_AUDIO_CTRL) | NAM_EXT_VRA);
    nam_write(NAM_PCM_FRONT_DAC_RATE, AUDIO_RATE);
  }
  u16 rate = nam_read(NAM_PCM_FRONT_DAC_RATE);
  LOG("codec ready: ext_id=%04x vra=%s rate=%u\n", ext_id,
      (ext_id & NAM_EXT_VRA) ? "yes" : "no", rate);
  if (AUDIO_RATE != rate) {
    LOG("codec rate is %u, not %u - output will be pitched wrong\n", rate,
        AUDIO_RATE);
  }
  return true;
}

// Leaves the engine halted; ac97d_poll() starts it.
static bool engine_init(u64 bdl_physical) {
  nabm_write8(NABM_PCM_OUT_BOX + BOX_CR, CR_RR);
  bool cleared = false;
  for (int i = 0; i < 1000; i++) {
    if (!(nabm_read8(NABM_PCM_OUT_BOX + BOX_CR) & CR_RR)) {
      cleared = true;
      break;
    }
    msleep(1);
  }
  if (!cleared) {
    LOG("PCM OUT reset bit never cleared\n");
    return false;
  }

  nabm_write16(NABM_PCM_OUT_BOX + BOX_SR, SR_WRITE_CLEAR);
  nabm_write32(NABM_PCM_OUT_BOX + BOX_BDBAR, (u32)bdl_physical);
  nabm_write8(NABM_PCM_OUT_BOX + BOX_LVI, 0);
  last_lvi_written = 0;
  return true;
}

// --- the pacing loop ---

// CIV is read either side of PICB and retried on a change, or PICB may
// describe a different entry than CIV named.
static bool read_hw_position(u64 *out_read_pos) {
  for (int attempt = 0; attempt < 8; attempt++) {
    u8 civ = nabm_read8(NABM_PCM_OUT_BOX + BOX_CIV);
    u16 picb = nabm_read16(NABM_PCM_OUT_BOX + BOX_PICB);
    if (civ != nabm_read8(NABM_PCM_OUT_BOX + BOX_CIV)) {
      continue;
    }
    if (civ >= AUDIO_PERIODS) {
      return false;
    }

    // PICB counts samples remaining, not frames.
    u32 frames_left = picb / AUDIO_CHANNELS;
    if (frames_left > AUDIO_PERIOD_FRAMES) {
      frames_left = AUDIO_PERIOD_FRAMES;
    }

    if (civ < last_civ) {
      civ_laps++;
    }
    last_civ = civ;

    u64 ring = region->ring_frames;
    u64 pos = (civ_laps * AUDIO_PERIODS + civ) * AUDIO_PERIOD_FRAMES +
              (AUDIO_PERIOD_FRAMES - frames_left);

    // Laps missed while descheduled: the card is never a ring behind the
    // producer.
    u64 write_pos = region->write_pos;
    int recovered = 0;
    while (pos + ring < write_pos && recovered < AUDIO_PERIODS) {
      civ_laps++;
      pos += ring;
      recovered++;
    }
    if (recovered > 0) {
      LOG("lost %d lap(s) of position - polling fell behind the ring\n",
          recovered);
    }
    // And it can never be ahead of what has been written: LVI only
    // ever names a period the producer finished.
    if (pos > write_pos) {
      pos = write_pos;
    }

    *out_read_pos = pos;
    return true;
  }
  return false;
}

static void engine_start(void) {
  last_civ = 0;
  civ_laps = 0;
  nabm_write16(NABM_PCM_OUT_BOX + BOX_SR, SR_WRITE_CLEAR);
  nabm_write8(NABM_PCM_OUT_BOX + BOX_CR, CR_RPBM);
  engine_running = true;
}

// LVI may only name a period the producer has finished, or a half-written
// period gets played.
static void update_lvi(void) {
  u64 complete_periods = region->write_pos / AUDIO_PERIOD_FRAMES;
  if (0 == complete_periods) {
    return;
  }
  u8 lvi = (u8)((complete_periods - 1) % AUDIO_PERIODS);
  if (lvi != last_lvi_written) {
    nabm_write8(NABM_PCM_OUT_BOX + BOX_LVI, lvi);
    last_lvi_written = lvi;
  }
}

// Temporary diagnostic
#define AC97D_POLL_DIAG 0

static void ac97d_poll(void) {
  if (!region) {
    return;
  }

#if AC97D_POLL_DIAG
  static u32 polls;
  if (0 == (polls++ % 100)) {
    LOG("poll#%u state=%u wp=%llu rp=%llu civ=%u picb=%u sr=%04x cr=%02x "
        "lvi=%u running=%d\n",
        polls, region->state, (unsigned long long)region->write_pos,
        (unsigned long long)region->read_pos,
        nabm_read8(NABM_PCM_OUT_BOX + BOX_CIV),
        nabm_read16(NABM_PCM_OUT_BOX + BOX_PICB),
        nabm_read16(NABM_PCM_OUT_BOX + BOX_SR),
        nabm_read8(NABM_PCM_OUT_BOX + BOX_CR), last_lvi_written,
        engine_running);
  }
#endif

  u64 read_pos;
  if (engine_running && read_hw_position(&read_pos)) {
    // Consumers interpolate against this clock: it may stall, never rewind.
    if (read_pos < last_read_pos) {
      read_pos = last_read_pos;
    }
    last_read_pos = read_pos;

    region->read_pos = read_pos;
    // played_at_us first: frames_played is the sequence counter readers check.
    region->played_at_us = now_us();
    region->frames_played = read_pos;
  }

  update_lvi();

  u16 sr = nabm_read16(NABM_PCM_OUT_BOX + BOX_SR);
  if (sr & SR_FIFOE) {
    nabm_write16(NABM_PCM_OUT_BOX + BOX_SR, SR_FIFOE);
  }

  if (!engine_running) {
    if (AUDIO_STATE_RUNNING == region->state &&
        region->write_pos >=
            (u64)START_THRESHOLD_PERIODS * AUDIO_PERIOD_FRAMES) {
      engine_start();
      LOG("engine started with %llu frames queued\n",
          (unsigned long long)region->write_pos);
    }
    return;
  }

  // DCH: the card reached LVI. Only an underrun while RUNNING; a mixer with
  // no clients parks the stream deliberately.
  if (sr & SR_DCH) {
    if (AUDIO_STATE_RUNNING == region->state && region->write_pos > read_pos) {
      region->underruns++;
      nabm_write16(NABM_PCM_OUT_BOX + BOX_SR, SR_WRITE_CLEAR);
      nabm_write8(NABM_PCM_OUT_BOX + BOX_CR, CR_RPBM);
    }
  }
}

// --- client interface ---

// "stream" mints the channel whose closure ends the stream; "region" then
// lends the ring on that channel.
static err_t ac97d_open(int connection, const char *path, int flags,
                        int *out_client, int *out_server, u64 request_id,
                        int reply) {
  (void)flags;
  (void)request_id;
  (void)reply;

  if (0 == strcmp(path, "stream")) {
    if (-1 != stream_conn) {
      return ERROR_FILE_ALREADY_EXISTS;
    }
    int reader, writer;
    if (-1 == channel(&reader, &writer)) {
      return ERROR_NO_MEMORY;
    }
    stream_conn = reader;
    *out_client = writer;
    *out_server = reader; // fs_server_run starts watching this for us
    return ERROR_SUCCESS;
  }

  if (0 == strcmp(path, "region")) {
    if (connection != stream_conn) {
      return ERROR_NO_FILE;
    }
    *out_client = region_od;
    // -1 so fsserver never closes region_od: the BDL points into it.
    *out_server = -1;
    return ERROR_SUCCESS;
  }

  return ERROR_NO_FILE;
}

// Back to the state open() found, or the next client inherits a running
// engine playing the last one's ring.
static void ac97d_close(int connection) {
  if (connection != stream_conn) {
    return;
  }
  LOG("stream released after %llu frames, %u underrun(s)\n",
      (unsigned long long)region->frames_played, region->underruns);

  nabm_write8(NABM_PCM_OUT_BOX + BOX_CR, 0); // pause
  engine_running = false;
  nabm_write16(NABM_PCM_OUT_BOX + BOX_SR, SR_WRITE_CLEAR);

  memset((u8 *)region + AUDIO_HEADER_SIZE, 0,
         (size_t)region->ring_frames * AUDIO_BYTES_PER_FRAME);
  region->write_pos = 0;
  region->read_pos = 0;
  region->frames_played = 0;
  region->played_at_us = 0;
  region->underruns = 0;
  region->state = AUDIO_STATE_PAUSED;
  last_read_pos = 0;

  nabm_write8(NABM_PCM_OUT_BOX + BOX_LVI, 0);
  last_lvi_written = 0;
  stream_conn = -1;
}

static const struct fs_server_ops ac97d_ops = {
    .open = ac97d_open,
    .close = ac97d_close,
};

// --- startup ---

static bool region_alloc(void) {
  // The protocol's agreed region length, which is what clients are
  // told - not pci_dma.size, the page-rounded allocation behind it.
  u64 bytes = audio_region_bytes(AUDIO_RING_FRAMES);

  struct pci_dma region_dma;
  err_t e;
  if (ERROR_SUCCESS !=
      (e = pci_dma_alloc(&device, bytes, PCI_DMA_LIMIT_32BIT, &region_dma))) {
    LOG("allocating the ring failed: %s (%d)\n", error_name(e), e);
    return false;
  }
  u64 phys = region_dma.device_addr;
  region_od = region_dma.od;
  region = region_dma.virt;
  region->magic = AUDIO_REGION_MAGIC;
  region->version = AUDIO_REGION_VERSION;
  region->format = AUDIO_FMT_S16LE;
  region->rate = AUDIO_RATE;
  region->channels = AUDIO_CHANNELS;
  region->ring_frames = AUDIO_RING_FRAMES;
  region->period_frames = AUDIO_PERIOD_FRAMES;
  region->gain_q16 = AUDIO_GAIN_UNITY;
  region->state = AUDIO_STATE_PAUSED;

  struct pci_dma bdl_dma;
  if (ERROR_SUCCESS !=
      (e = pci_dma_alloc(&device, 4096, PCI_DMA_LIMIT_32BIT, &bdl_dma))) {
    LOG("allocating the BDL failed: %s (%d)\n", error_name(e), e);
    return false;
  }
  u64 bdl_phys = bdl_dma.device_addr;
  bdl = bdl_dma.virt;

  bdl_build(phys + AUDIO_HEADER_SIZE);
  LOG("ring %llu bytes at device %08llx, bdl at device %08llx, "
      "%d periods of %d frames\n",
      (unsigned long long)bytes, (unsigned long long)phys,
      (unsigned long long)bdl_phys, AUDIO_PERIODS, AUDIO_PERIOD_FRAMES);

  if (!engine_init(bdl_phys)) {
    return false;
  }
  return true;
}

int main(int argc, char **argv) {
  if (argc < 3) {
    LOG("usage: ac97d <pci-path> <serve-path>\n");
    return 1;
  }

  err_t e;
  if (ERROR_SUCCESS != (e = pci_open(&device, argv[1]))) {
    LOG("'%s' not in our mount table: %s (%d)\n", argv[1], error_name(e), e);
    return 1;
  }
  LOG("started for %s\n", argv[1]);

  // The device decodes its two BARs only with I/O space enabled, and
  // cannot reach the BDL without bus mastering.
  if (ERROR_SUCCESS !=
      (e = pci_command_set(&device,
                           PCI_COMMAND_IO_SPACE | PCI_COMMAND_BUS_MASTER, 0))) {
    LOG("enabling I/O space and bus mastering failed: %s (%d)\n", error_name(e),
        e);
    return 1;
  }

  if (ERROR_SUCCESS != (e = pci_open_ioport(&device, 0, &nam)) ||
      ERROR_SUCCESS != (e = pci_open_ioport(&device, 1, &nabm))) {
    LOG("opening the ioport ranges failed: %s (%d)\n", error_name(e), e);
    return 1;
  }

  if (!codec_init()) {
    return 1;
  }
  if (!region_alloc()) {
    return 1;
  }

  int serve_reader;
  if (-1 == mount_table_resolve(argv[2], &serve_reader, NULL)) {
    LOG("'%s' not in our mount table: %s (errno %d)\n", argv[2],
        strerror(errno), errno);
    return 1;
  }
  LOG("serving '%s'\n", argv[2]);

  int server_channels[] = {serve_reader};
  fs_server_run(server_channels, 1, &ac97d_ops, ac97d_poll);

}
