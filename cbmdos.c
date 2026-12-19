/*
 * cbmdos.c
 *
 * Commodore disk drive for D64, D71 and D81 images (read only)
 */

#include <stdlib.h>
#include <string.h>

#include "cbmdos.h"

#define CHANNELS       4
#define COMMAND_SA     15
#define NAME_LEN       16
#define INPUT_LEN      42
#define CHUNK          128      // the core needs 64 at least, except in the last one

enum { IMG_NONE, IMG_D64, IMG_D71, IMG_D81 };
enum { CH_FREE, CH_FILE, CH_DIR, CH_BUFFER };
enum { DIR_HEADER, DIR_ENTRIES, DIR_FOOTER, DIR_END };

typedef struct {
  uint8_t mode;
  uint8_t sa;
  uint8_t track, sector;        // file: position in the chain
  uint16_t pos;
  uint16_t end;                 // direct access buffer: bytes to read
  uint16_t blocks;              // file: limit for broken chains
  bool ended;
  uint16_t back;                // file and directory: bytes returned by the core
  uint8_t buffer[256];          // returned bytes or direct access buffer
} channel_t;

typedef struct {
  uint8_t type;
  uint32_t size;
  uint8_t tracks;
  char status[40];
  uint8_t status_len, status_pos;
  channel_t ch[CHANNELS];
} drive_t;

static const cbmdos_io_t *io;
static drive_t *drives;         // allocated when a core needs the drives

static uint8_t *sector;         // last sector read
static uint32_t sector_offset;
static uint8_t sector_drive;

static uint8_t cur;             // drive and secondary address in use
static uint8_t cur_sa;
static bool opening;
static uint8_t input[INPUT_LEN];
static uint8_t input_len;

static uint8_t *history;        // last 256 bytes sent to the core
static uint16_t sent;
static uint16_t taken;
static uint8_t credit;

static struct {                 // only one directory at a time
  uint8_t stage;
  uint8_t track, sector, entry;
  uint8_t sectors;
  uint8_t pattern[NAME_LEN + 1];
  uint8_t line[34];
  uint8_t len, pos;
} dir;

static void set_status(drive_t *d, uint8_t code, const char *text, uint8_t track, uint8_t sec) {
  char *p = d->status;
  *p++ = '0' + code / 10;
  *p++ = '0' + code % 10;
  *p++ = ',';
  while (*text) *p++ = *text++;
  *p++ = ',';
  *p++ = '0' + track / 10;
  *p++ = '0' + track % 10;
  *p++ = ',';
  *p++ = '0' + sec / 10;
  *p++ = '0' + sec % 10;
  *p++ = '\r';
  d->status_len = p - d->status;
  d->status_pos = 0;
}

static void status_ok(drive_t *d) {
  set_status(d, 0, " OK", 0, 0);
}

static void status_version(drive_t *d) {
  set_status(d, 73, d->type == IMG_D81 ? "COPYRIGHT CBM DOS V10 1581" :
                    d->type == IMG_D71 ? "CBM DOS V3.0 1571" : "CBM DOS V2.6 1541", 0, 0);
}

////////////////// Image //////////////////

static uint8_t sectors_in_track(uint8_t track) {
  return track < 18 ? 21 : track < 25 ? 19 : track < 31 ? 18 : 17;
}

static bool read_sector(uint8_t drive, uint8_t track, uint8_t sec) {
  drive_t *d = &drives[drive];
  uint32_t block = sec;

  if (!track || track > d->tracks) return false;
  if (d->type == IMG_D81) {
    if (sec >= 40) return false;
    block += (track - 1) * 40;
  } else {
    if (d->type == IMG_D71 && track > 35) {
      block += 683;
      track -= 35;
    }
    if (sec >= sectors_in_track(track)) return false;
    while (--track) block += sectors_in_track(track);
  }

  block <<= 8;
  if (sector_drive == drive && sector_offset == block) return true;
  sector_drive = 0xff;
  if (block + 256 > d->size || !io->read(drive, block, sector, 256)) return false;
  sector_drive = drive;
  sector_offset = block;
  return true;
}

static void dir_location(drive_t *d, uint8_t *track, uint8_t *sec) {
  *track = d->type == IMG_D81 ? 40 : 18;
  *sec = d->type == IMG_D81 ? 3 : 1;
}

static bool match(const uint8_t *pattern, const uint8_t *name) {
  for (uint8_t i = 0; i < NAME_LEN; i++) {
    uint8_t c = name[i] == 0xa0 ? 0 : name[i];
    if (pattern[i] == '*') return true;
    if (!c || !pattern[i]) return c == pattern[i];
    if (pattern[i] != '?' && pattern[i] != c) return false;
  }
  return true;
}

////////////////// Directory //////////////////

static void line_start(uint16_t number) {
  dir.len = 0;
  dir.pos = 0;
  dir.line[dir.len++] = 1;      // link, BASIC fixes it
  dir.line[dir.len++] = 1;
  dir.line[dir.len++] = number;
  dir.line[dir.len++] = number >> 8;
}

static void line_text(const char *text) {
  while (*text) dir.line[dir.len++] = *text++;
}

static uint16_t blocks_free(uint8_t drive) {
  drive_t *d = &drives[drive];
  uint16_t free = 0;
  uint8_t t;

  if (d->type == IMG_D81) {
    for (t = 0; t < 80; t++)
      if (t != 39 && read_sector(drive, 40, t < 40 ? 1 : 2)) free += sector[0x10 + (t % 40) * 6];
  } else if (read_sector(drive, 18, 0)) {
    for (t = 1; t <= 35; t++)
      if (t != 18) free += sector[t * 4];
    if (d->type == IMG_D71)
      for (t = 36; t <= 70; t++)
        if (t != 53) free += sector[0xdd + t - 36];
  }
  return free;
}

// Next line of the directory, as the lines of a BASIC program
static void dir_line(uint8_t drive) {
  static const char types[][4] = {"DEL", "SEQ", "PRG", "USR", "REL", "CBM", "???", "???"};
  drive_t *d = &drives[drive];
  uint8_t i;

  if (dir.stage == DIR_HEADER) {
    bool d81 = d->type == IMG_D81;
    const uint8_t *name = &sector[d81 ? 0x04 : 0x90];
    const uint8_t *id = &sector[d81 ? 0x16 : 0xa2];
    if (!read_sector(drive, d81 ? 40 : 18, 0)) memset(sector, ' ', 256), sector_drive = 0xff;
    line_start(0);
    memmove(&dir.line[2], dir.line, 4);
    dir.line[0] = 0x01;         // load address
    dir.line[1] = 0x04;
    dir.len = 6;
    line_text("\x12\"");
    for (i = 0; i < NAME_LEN; i++) dir.line[dir.len++] = name[i] == 0xa0 ? ' ' : name[i];
    line_text("\" ");
    for (i = 0; i < 5; i++) dir.line[dir.len++] = id[i] == 0xa0 ? ' ' : id[i];
    dir.line[dir.len++] = 0;
    dir.stage = DIR_ENTRIES;
    return;
  }

  while (dir.stage == DIR_ENTRIES) {
    const uint8_t *e;
    uint16_t blocks;

    if (!dir.sectors || !read_sector(drive, dir.track, dir.sector)) {
      dir.stage = DIR_FOOTER;
      break;
    }
    e = &sector[dir.entry * 32];
    if (++dir.entry == 8) {
      dir.entry = 0;
      dir.sectors--;
      dir.track = sector[0];
      dir.sector = sector[1];
    }
    if (!e[2] || !match(dir.pattern, &e[5])) continue;

    blocks = e[30] | e[31] << 8;
    line_start(blocks);
    line_text(blocks < 10 ? "   " : blocks < 100 ? "  " : blocks < 1000 ? " " : "");
    line_text("\"");
    for (i = 0; i < NAME_LEN && e[5 + i] != 0xa0; i++) dir.line[dir.len++] = e[5 + i];
    line_text("\"");
    for (; i < NAME_LEN; i++) line_text(" ");
    line_text(e[2] & 0x80 ? " " : "*");
    line_text(types[e[2] & 7]);
    line_text(e[2] & 0x40 ? "<" : " ");
    dir.line[dir.len++] = 0;
    return;
  }

  if (dir.stage == DIR_FOOTER) {
    line_start(blocks_free(drive));
    line_text("BLOCKS FREE.");
    dir.line[dir.len++] = 0;
    dir.line[dir.len++] = 0;    // end of the program
    dir.line[dir.len++] = 0;
    dir.stage = DIR_END;
  }
}

////////////////// Channels //////////////////

static channel_t *get_channel(drive_t *d, uint8_t sa) {
  for (uint8_t i = 0; i < CHANNELS; i++)
    if (d->ch[i].mode != CH_FREE && d->ch[i].sa == sa) return &d->ch[i];
  return NULL;
}

static void close_channel(drive_t *d, uint8_t sa) {
  channel_t *ch = get_channel(d, sa);
  if (ch) ch->mode = CH_FREE;
}

static void start_file(channel_t *ch, uint8_t drive, uint8_t track, uint8_t sec) {
  ch->mode = CH_FILE;
  ch->track = track;
  ch->sector = sec;
  ch->pos = 2;
  ch->blocks = drives[drive].size >> 8;
  ch->ended = !read_sector(drive, track, sec) || (!sector[0] && sector[1] < 2);
}

static bool find_file(uint8_t drive, const uint8_t *pattern, char type, uint8_t *track, uint8_t *sec) {
  static const char letters[] = "DSPURC";
  drive_t *d = &drives[drive];
  uint8_t t, s, limit = 255;

  dir_location(d, &t, &s);
  while (t && limit-- && read_sector(drive, t, s)) {
    for (uint8_t i = 0; i < 8; i++) {
      const uint8_t *e = &sector[i * 32];
      if (!(e[2] & 7) || (e[2] & 7) > 5) continue;
      if (type && letters[e[2] & 7] != type) continue;
      if (!match(pattern, &e[5])) continue;
      *track = e[3];
      *sec = e[4];
      return true;
    }
    t = sector[0];
    s = sector[1];
  }
  return false;
}

static void open_channel(void) {
  drive_t *d = &drives[cur];
  channel_t *ch = NULL;
  uint8_t pattern[NAME_LEN + 1];
  uint8_t *name = input, *p;
  uint8_t i, len, track, sec;
  char type = 0;
  bool write = (cur_sa == 1);

  close_channel(d, cur_sa);
  if (!input_len) return;
  for (i = 0; i < CHANNELS && !ch; i++)
    if (d->ch[i].mode == CH_FREE) ch = &d->ch[i];
  if (!ch) {
    set_status(d, 70, "NO CHANNEL", 0, 0);
    return;
  }
  status_ok(d);
  ch->sa = cur_sa;
  ch->back = 0;

  if (name[0] == '#') {
    memset(ch->buffer, 0, sizeof(ch->buffer));
    ch->mode = CH_BUFFER;
    ch->pos = 0;
    ch->end = 256;
    return;
  }

  // Options: name,type,mode
  len = input_len;
  for (i = 0; i < len; i++) {
    if (name[i] != ',') continue;
    for (p = &name[i]; p < &input[input_len]; p++) {
      if (*p != ',' || p + 1 >= &input[input_len]) continue;
      if (p[1] == 'W' || p[1] == 'A') write = true;
      else if (p[1] != 'R') type = p[1];
    }
    len = i;
  }

  bool directory = (name[0] == '$');
  if (directory) { name++; len--; }
  if (!directory && len && name[0] == '@') { name++; len--; write = true; }
  for (i = 0; i < len; i++)
    if (name[i] == ':') break;
  if (i < len) { name += i + 1; len -= i + 1; }
  else if (directory && len == 1 && (*name == '0' || *name == '1')) len = 0;

  if (len > NAME_LEN) len = NAME_LEN;
  memset(pattern, 0, sizeof(pattern));
  memcpy(pattern, name, len);

  if (directory && cur_sa) {
    start_file(ch, cur, d->type == IMG_D81 ? 40 : 18, 0);
  } else if (directory) {
    if (!len) pattern[0] = '*';
    memcpy(dir.pattern, pattern, sizeof(pattern));
    dir_location(d, &dir.track, &dir.sector);
    dir.entry = 0;
    dir.sectors = 255;
    dir.stage = DIR_HEADER;
    dir.len = dir.pos = 0;
    for (i = 0; i < CHANNELS; i++)
      if (d->ch[i].mode == CH_DIR) d->ch[i].mode = CH_FREE;
    ch->mode = CH_DIR;
    ch->ended = false;
  } else if (write) {
    set_status(d, 26, "WRITE PROTECT ON", 0, 0);
  } else if (!find_file(cur, pattern, type, &track, &sec)) {
    set_status(d, 62, "FILE NOT FOUND", 0, 0);
  } else {
    start_file(ch, cur, track, sec);
  }
}

// Next byte of a file or a directory, only if it has not ended
static uint8_t next_byte(channel_t *ch) {
  uint8_t c;

  if (ch->mode == CH_DIR) {
    if (dir.pos == dir.len) dir_line(cur);
    c = dir.line[dir.pos++];
    ch->ended = (dir.pos == dir.len && dir.stage == DIR_END);
    return c;
  }

  if (!read_sector(cur, ch->track, ch->sector)) {
    ch->ended = true;
    return 0;
  }
  c = sector[ch->pos];
  if (!sector[0] && ch->pos >= sector[1]) {
    ch->ended = true;
  } else if (++ch->pos == 256) {
    ch->track = sector[0];
    ch->sector = sector[1];
    ch->pos = 2;
    // An empty last sector or a chain in a loop end the file here
    if (!--ch->blocks || !read_sector(cur, ch->track, ch->sector) || (!sector[0] && sector[1] < 2))
      ch->ended = true;
  }
  return c;
}

////////////////// Commands //////////////////

static uint8_t get_numbers(const uint8_t *p, uint8_t *values, uint8_t max) {
  const uint8_t *end = &input[input_len];
  uint8_t n = 0;

  while (p < end && n < max) {
    while (p < end && (*p < '0' || *p > '9')) p++;
    if (p == end) break;
    values[n] = 0;
    while (p < end && *p >= '0' && *p <= '9') values[n] = values[n] * 10 + *p++ - '0';
    n++;
  }
  return n;
}

static void reset_drive(drive_t *d) {
  for (uint8_t i = 0; i < CHANNELS; i++) d->ch[i].mode = CH_FREE;
}

static void run_command(void) {
  drive_t *d = &drives[cur];
  channel_t *ch;
  uint8_t v[4] = {0, 0, 0, 0};
  uint8_t c0, c2;

  // The memory commands are binary, they can have a CR
  if (input_len > 2 && input[0] == 'M' && input[1] == '-') {
    status_ok(d);
    if (input[2] == 'R') {
      uint8_t n = input_len > 5 ? input[5] : 1;
      if (!n || n > sizeof(d->status)) n = 1;
      memset(d->status, 0, n);
      d->status_len = n;
    }
    return;
  }

  while (input_len && input[input_len - 1] == '\r') input_len--;
  if (!input_len) return;
  c0 = input[0];
  c2 = input_len > 2 ? input[2] : 0;

  status_ok(d);
  if (c0 == 'I') {
    sector_drive = 0xff;
  } else if (c0 == 'U' && input_len > 1) {
    switch (input[1]) {
      case '1': case 'A':
        if (get_numbers(&input[2], v, 4) < 4) {
          set_status(d, 30, "SYNTAX ERROR", 0, 0);
        } else if (!(ch = get_channel(d, v[0])) || ch->mode != CH_BUFFER) {
          set_status(d, 70, "NO CHANNEL", 0, 0);
        } else if (!read_sector(cur, v[2], v[3])) {
          set_status(d, 66, "ILLEGAL TRACK OR SECTOR", v[2] % 100, v[3] % 100);
        } else {
          memcpy(ch->buffer, sector, 256);
          ch->pos = 0;
          ch->end = 256;
        }
        break;
      case '2': case 'B':
        set_status(d, 26, "WRITE PROTECT ON", 0, 0);
        break;
      case '9': case 'I': case ':': case 'J':
        if (input_len > 2 && (c2 == '+' || c2 == '-')) break;   // bus speed
        reset_drive(d);
        status_version(d);
        break;
      case '0':
        if (c2 != '>') set_status(d, 31, "SYNTAX ERROR", 0, 0); // no burst mode
        break;
      default:
        set_status(d, 31, "SYNTAX ERROR", 0, 0);
    }
  } else if (c0 == 'B' && input_len > 2 && c2 == 'P') {
    if (get_numbers(&input[3], v, 2) < 2 || !(ch = get_channel(d, v[0])) || ch->mode != CH_BUFFER) {
      set_status(d, 70, "NO CHANNEL", 0, 0);
    } else {
      ch->pos = v[1];
    }
  } else if (c0 == 'B' && input_len > 2 && c2 == 'R') {
    if (get_numbers(&input[3], v, 4) < 4 || !(ch = get_channel(d, v[0])) || ch->mode != CH_BUFFER) {
      set_status(d, 70, "NO CHANNEL", 0, 0);
    } else if (!read_sector(cur, v[2], v[3])) {
      set_status(d, 66, "ILLEGAL TRACK OR SECTOR", v[2] % 100, v[3] % 100);
    } else {
      memcpy(ch->buffer, sector, 256);
      ch->pos = 1;
      ch->end = sector[0] + 1;
    }
  } else if (c0 == 'S' || c0 == 'N' || c0 == 'R' || c0 == 'C' || c0 == 'V' || c0 == 'B') {
    set_status(d, 26, "WRITE PROTECT ON", 0, 0);
  } else {
    set_status(d, 31, "SYNTAX ERROR", 0, 0);
  }
}

////////////////// Bus //////////////////

static void talk(uint8_t id) {
  drive_t *d = &drives[cur];
  uint8_t frame[3 + CHUNK];
  uint8_t n = 0;
  bool last = false;

  if (cur_sa == COMMAND_SA) {
    while (n < CHUNK && d->status_pos < d->status_len) frame[3 + n++] = d->status[d->status_pos++];
    last = (d->status_pos == d->status_len);
  } else {
    channel_t *ch = get_channel(d, cur_sa);
    if (ch && ch->mode == CH_BUFFER) {
      if (ch->pos >= ch->end) ch->pos = 0;
      while (n < CHUNK && ch->pos < ch->end) frame[3 + n++] = ch->buffer[ch->pos++];
      last = (ch->pos >= ch->end);
    } else if (ch) {
      uint16_t i = 0;
      while (n < CHUNK && i < ch->back) frame[3 + n++] = ch->buffer[i++];
      ch->back -= i;
      memmove(ch->buffer, &ch->buffer[i], ch->back);
      if (!ch->back)
        while (n < CHUNK && !ch->ended) frame[3 + n++] = next_byte(ch);
      last = (ch->ended && !ch->back);
    }
  }

  frame[0] = n ? CBMDOS_TX_DATA : CBMDOS_TX_NO_DATA;
  frame[1] = id;
  frame[2] = last;
  for (uint8_t i = 0; i < n; i++) history[(uint8_t)sent++] = frame[3 + i];
  io->send(frame, n ? n + 3 : 2);
}

// The computer can stop at any byte, what it did not take is sent again
static void talk_end(void) {
  drive_t *d = &drives[cur];
  uint16_t left = sent - taken;

  if (left > 256) left = 0;
  if (cur_sa == COMMAND_SA) {
    d->status_pos -= left;
    if (sent && d->status_pos == d->status_len) status_ok(d);
  } else {
    channel_t *ch = get_channel(d, cur_sa);
    if (ch && ch->mode == CH_BUFFER) {
      ch->pos -= left;
    } else if (ch && left) {
      if (left + ch->back > 256) ch->back = 256 - left;
      memmove(&ch->buffer[left], ch->buffer, ch->back);
      for (uint16_t i = 0; i < left; i++) ch->buffer[i] = history[(uint8_t)(sent - left + i)];
      ch->back += left;
    }
  }
  sent = 0;
}

static void attention(uint8_t value) {
  uint8_t device = value & 0x1f;

  switch (value & 0xe0) {
    case 0x20:
    case 0x40:
      if (device == 0x1f) {
        // The name or the command is complete when the computer ends
        if (opening && cur_sa != COMMAND_SA) open_channel();
        else if (cur_sa == COMMAND_SA && input_len) run_command();
        opening = false;
        input_len = 0;
      } else if (device >= 8 && device < 8 + CBMDOS_DRIVES) {
        cur = device - 8;
        cur_sa = 0;
        input_len = 0;
        sent = 0;
      }
      break;
    default:
      cur_sa = value & 0x0f;
      opening = (value & 0xf0) == 0xf0;
      if ((value & 0xf0) == 0xe0) {
        if (cur_sa == COMMAND_SA) reset_drive(&drives[cur]);
        else close_channel(&drives[cur], cur_sa);
      }
  }
}

static void send_devices(void) {
  uint8_t frame[2] = {CBMDOS_TX_DEVICES, 0};
  for (uint8_t i = 0; i < CBMDOS_DRIVES; i++)
    if (drives[i].type != IMG_NONE) frame[1] |= 1 << i;
  io->send(frame, sizeof(frame));
}

void cbmdos_message(uint8_t type, uint8_t value) {
  channel_t *ch;

  switch (type) {
    case CBMDOS_MSG_RESET:
      for (uint8_t i = 0; i < CBMDOS_DRIVES; i++) {
        reset_drive(&drives[i]);
        if (drives[i].type != IMG_NONE) status_version(&drives[i]);
      }
      opening = false;
      input_len = 0;
      credit = 0;
      sent = 0;
      send_devices();
      break;

    case CBMDOS_MSG_ATN:
      attention(value);
      break;

    case CBMDOS_MSG_DATA:
    case CBMDOS_MSG_EOI:
      credit++;
      if (opening || cur_sa == COMMAND_SA) {
        if (input_len < INPUT_LEN) input[input_len++] = value;
      } else if ((ch = get_channel(&drives[cur], cur_sa)) && ch->mode == CH_BUFFER) {
        ch->buffer[ch->pos & 0xff] = value;
        ch->pos = (ch->pos + 1) & 0xff;
      }
      break;

    case CBMDOS_MSG_REQUEST:
      talk(value);
      break;

    case CBMDOS_MSG_TAKEN_L:
      taken = value;
      break;

    case CBMDOS_MSG_TAKEN_H:
      taken |= value << 8;
      talk_end();
      break;
  }
}

void cbmdos_poll(void) {
  if (credit) {
    uint8_t frame[2] = {CBMDOS_TX_CREDIT, credit};
    credit = 0;
    io->send(frame, sizeof(frame));
  }
}

bool cbmdos_init(const cbmdos_io_t *functions) {
  if (!drives) {
    drives = malloc(sizeof(drive_t) * CBMDOS_DRIVES + 512);
    if (!drives) return false;
    sector = (uint8_t *)(drives + CBMDOS_DRIVES);
    history = sector + 256;
  }
  io = functions;
  memset(drives, 0, sizeof(drive_t) * CBMDOS_DRIVES);
  sector_drive = 0xff;
  opening = false;
  input_len = 0;
  credit = 0;
  sent = 0;
  return true;
}

void cbmdos_mount(uint8_t drive, uint32_t size) {
  drive_t *d;

  if (drive >= CBMDOS_DRIVES) return;
  d = &drives[drive];
  reset_drive(d);
  sector_drive = 0xff;
  d->size = size;
  // With or without the error bytes at the end
  if (size == 174848 || size == 175531) { d->type = IMG_D64; d->tracks = 35; }
  else if (size == 196608 || size == 197376) { d->type = IMG_D64; d->tracks = 40; }
  else if (size == 205312 || size == 206114) { d->type = IMG_D64; d->tracks = 42; }
  else if (size == 349696 || size == 351062) { d->type = IMG_D71; d->tracks = 70; }
  else if (size == 819200 || size == 822400) { d->type = IMG_D81; d->tracks = 80; }
  else d->type = IMG_NONE;
  if (d->type != IMG_NONE) status_version(d);
  send_devices();
}
