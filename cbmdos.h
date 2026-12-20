/*
 * cbmdos.h
 *
 * Commodore disk drive for D64, D71 and D81 images
 *
 * The core has the timing of the IEC bus and sends the commands and the data as
 * messages. Nothing here depends on the hardware, the image and the core are
 * reached through the functions in cbmdos_io_t.
 */

#ifndef CBMDOS_H
#define CBMDOS_H

#include <inttypes.h>
#include <stdbool.h>

#define CBMDOS_DRIVES      2    // device 8 and up

// Messages from the core, followed by a value
#define CBMDOS_MSG_RESET   'I'  // the core was reset
#define CBMDOS_MSG_ATN     'A'  // command byte under ATN
#define CBMDOS_MSG_DATA    'D'
#define CBMDOS_MSG_EOI     'E'  // data, the last byte
#define CBMDOS_MSG_REQUEST 'R'  // data needed to talk, the value identifies the talk
#define CBMDOS_MSG_TAKEN_L 'L'  // bytes taken by the computer in the last talk
#define CBMDOS_MSG_TAKEN_H 'H'
#define CBMDOS_MSG_BURST   'B'  // the bus is free after a command, the value identifies a burst

// Frames to the core
#define CBMDOS_TX_DEVICES  0x01 // mask
#define CBMDOS_TX_CREDIT   0x02 // data bytes that can be received
#define CBMDOS_TX_DATA     0x03 // talk id, last, data...
#define CBMDOS_TX_NO_DATA  0x04 // talk id
#define CBMDOS_TX_BURST    0x05 // burst id, data to the computer
#define CBMDOS_TX_BURST_RX 0x06 // burst id, blocks of 256 bytes from the computer

typedef struct {
  bool (*read)(uint8_t drive, uint32_t offset, uint8_t *buffer, uint16_t len);
  bool (*write)(uint8_t drive, uint32_t offset, const uint8_t *buffer, uint16_t len);
  void (*send)(const uint8_t *data, uint16_t len);
} cbmdos_io_t;

bool cbmdos_init(const cbmdos_io_t *io); // false if there is no memory
void cbmdos_mount(uint8_t drive, uint32_t size, bool writable); // size 0 to unmount
void cbmdos_message(uint8_t type, uint8_t value);
void cbmdos_poll(void);                          // after the messages available

#endif /* CBMDOS_H */
