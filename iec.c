/*
 * iec.c
 *
 * Commodore disk drives for the cores with an IEC bus engine (FEAT_IEC)
 *
 * The messages of the core come in the serial channel 3 and the answers go with
 * UIO_SIO_OUT, one frame in each transfer. The images are the ones mounted in
 * the slots 0 (device 8) and 1 (device 9).
 */

#ifdef HAVE_IEC

#include <stdio.h>
#include <string.h>

#include "cbmdos.h"
#include "debug.h"
#include "hardware.h"
#include "idxfile.h"
#include "iec.h"
#include "serial_sink.h"
#include "user_io.h"

#define IEC_CHANNEL    3
#define QUEUE_SIZE     128    // power of 2
#define SAVE_TIME      100    // ms without activity to write it to the card
#define LED_TIME       300    // ms, longer than the time between data requests

static uint8_t queue[QUEUE_SIZE];
static uint8_t queue_wr, queue_rd;

static uint8_t unsaved;         // drives with data that can be in memory only
static unsigned long save_timer;

static bool enabled;
static bool led_on;
static unsigned long led_timer;

static struct {
  bool valid;
  DWORD cluster;
  FSIZE_t size;
} mounted[CBMDOS_DRIVES];

// The SPI transfer is still open here, the messages have to wait for iec_poll
static void iec_receive(uint8_t data) {
  queue[queue_wr++ & (QUEUE_SIZE - 1)] = data;
}

static serial_sink_t iec_sink = {IEC_CHANNEL, 62, 0, iec_receive, 0};

static bool iec_read(uint8_t drive, uint32_t offset, uint8_t *buffer, uint16_t len) {
  FIL *file = &sd_image[drive].file;
  UINT br;

  if (f_lseek(file, offset) == FR_OK && f_read(file, buffer, len, &br) == FR_OK && br == len) return true;
  iprintf("IEC device %d: cannot read at %lu\n", drive + 8, (unsigned long)offset);
  return false;
}

static bool iec_write(uint8_t drive, uint32_t offset, const uint8_t *buffer, uint16_t len) {
  FIL *file = &sd_image[drive].file;
  UINT bw;

  unsaved |= 1 << drive;
  if (f_lseek(file, offset) == FR_OK && f_write(file, buffer, len, &bw) == FR_OK && bw == len) return true;
  iprintf("IEC device %d: cannot write at %lu\n", drive + 8, (unsigned long)offset);
  return false;
}

static void iec_send(const uint8_t *data, uint16_t len) {
  user_io_serial_tx((char *)data, len);
}

static const cbmdos_io_t iec_io = {iec_read, iec_write, iec_send};

void iec_init() {
  static bool registered = false;

  if (!registered) registered = serial_sink_register(&iec_sink);
  queue_wr = queue_rd = 0;
  memset(mounted, 0, sizeof(mounted));
  led_on = false;
  unsaved = 0;
  enabled = cbmdos_init(&iec_io);
  iprintf("IEC drives %s\n", enabled ? "enabled" : "disabled, no memory");
}

static void iec_check_images() {
  for (uint8_t i = 0; i < CBMDOS_DRIVES; i++) {
    IDXFile *image = &sd_image[i];
    bool valid = image->valid;

    if (valid == mounted[i].valid &&
        (!valid || (image->file.obj.sclust == mounted[i].cluster && f_size(&image->file) == mounted[i].size)))
      continue;

    mounted[i].valid = valid;
    mounted[i].cluster = image->file.obj.sclust;
    mounted[i].size = f_size(&image->file);
    cbmdos_mount(i, valid ? mounted[i].size : 0, image->file.flag & FA_WRITE);
    iprintf("IEC device %d: %s\n", i + 8, !valid ? "no image" : image->file.flag & FA_WRITE ? "image mounted" : "image mounted, read only");
  }
}

// The light of the drive, on while the computer uses it
static void iec_led(bool active) {
  if (active) {
    DISKLED_ON
    led_on = true;
    led_timer = GetTimer(LED_TIME);
  } else if (led_on && CheckTimer(led_timer)) {
    DISKLED_OFF
    led_on = false;
  }
}

void iec_poll() {
  bool active = false;

  if (!enabled) return;

  iec_check_images();
  while ((uint8_t)(queue_wr - queue_rd) >= 2) {
    uint8_t type = queue[queue_rd++ & (QUEUE_SIZE - 1)];
    uint8_t value = queue[queue_rd++ & (QUEUE_SIZE - 1)];
    cbmdos_message(type, value);
    if (type != CBMDOS_MSG_RESET) active = true;
  }
  cbmdos_poll();
  iec_led(active);

  if (active) save_timer = GetTimer(SAVE_TIME);
  else if (unsaved && CheckTimer(save_timer)) {
    for (uint8_t i = 0; i < CBMDOS_DRIVES; i++)
      if ((unsaved & (1 << i)) && sd_image[i].valid) f_sync(&sd_image[i].file);
    unsaved = 0;
  }
}

#endif // HAVE_IEC
