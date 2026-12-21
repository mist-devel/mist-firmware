/*
 * cbmdos.c
 *
 * Commodore disk drive for D64, D71 and D81 images
 *
 * What is on the disk is right after each write: the blocks are allocated before
 * using them, a new file is not closed until it is complete and the blocks of a
 * deleted file are free when it is not in the directory.
 */

#ifdef HAVE_IEC

#include <stdlib.h>
#include <string.h>

#include "cbmdos.h"

#define CHANNELS       4
#define COMMAND_SA     15
#define NAME_LEN       16
#define INPUT_LEN      42
#define CHUNK          128      // the core needs 64 at least, except in the last one

enum { IMG_NONE, IMG_D64, IMG_D71, IMG_D81 };
enum { CH_FREE, CH_FILE, CH_DIR, CH_BUFFER, CH_WRITE };
enum { DIR_HEADER, DIR_ENTRIES, DIR_FOOTER, DIR_END };
enum { BURST_NONE, BURST_HEAD, BURST_SECTORS, BURST_FILE, BURST_WRITE };

typedef struct {
  uint8_t mode;
  uint8_t sa;
  uint8_t track, sector;        // file: position in the chain
  uint16_t pos;
  uint16_t end;                 // direct access buffer: bytes to read
  uint16_t blocks;              // file: limit for broken chains
  bool ended;
  uint16_t back;                // file and directory: bytes returned by the core
  uint8_t buffer[256];          // returned bytes, direct access or sector to write
  uint8_t first_track, first_sector; // file to write
  uint8_t old_track, old_sector; // the one that it replaces
  uint8_t dir_track, dir_sector, dir_entry;
  uint8_t type;
} channel_t;

typedef struct {
  uint8_t type;
  uint32_t size;
  uint8_t tracks;
  bool writable;
  bool autoboot;                // the boot program of a D81 waits for the next sector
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

static struct {                 // burst command of the C128
  uint8_t mode;
  uint8_t drive;
  uint8_t head[8];              // bytes before the data of each block
  uint8_t head_len, head_pos;
  uint8_t track, sector;        // sectors: next one, physical in D81
  uint8_t side;
  uint8_t count;                // sectors left
  uint16_t pos, end;            // in the block
  uint8_t interleave;           // between sectors, 0 for the default
  bool first;
  bool done;
  bool failed;
  uint8_t data[256];            // to write
  channel_t *file;
} burst;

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

static bool locate(uint8_t drive, uint8_t track, uint8_t sec, uint32_t *offset) {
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
  *offset = block << 8;
  return *offset + 256 <= d->size;
}

static bool read_sector(uint8_t drive, uint8_t track, uint8_t sec) {
  uint32_t offset;

  drives[drive].autoboot = false;
  if (!locate(drive, track, sec, &offset)) return false;
  if (sector_drive == drive && sector_offset == offset) return true;
  sector_drive = 0xff;
  if (!io->read(drive, offset, sector, 256)) return false;
  sector_drive = drive;
  sector_offset = offset;
  return true;
}

static bool write_sector(uint8_t drive, uint8_t track, uint8_t sec, const uint8_t *data) {
  uint32_t offset;

  drives[drive].autoboot = false;
  if (!drives[drive].writable || !locate(drive, track, sec, &offset)) return false;
  if (data != sector && sector_drive == drive && sector_offset == offset) sector_drive = 0xff;
  return io->write(drive, offset, data, 256);
}

// The last sector read, after changing it
static bool write_back(void) {
  if (sector_drive != 0xff && drives[sector_drive].writable && io->write(sector_drive, sector_offset, sector, 256))
    return true;
  sector_drive = 0xff;
  return false;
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

////////////////// Block allocation //////////////////

static uint8_t track_sectors(drive_t *d, uint8_t track) {
  return d->type == IMG_D81 ? 40 : sectors_in_track(track > 35 ? track - 35 : track);
}

// Tracks with blocks in the BAM
static uint8_t bam_tracks(uint8_t drive) {
  drive_t *d = &drives[drive];
  if (d->type == IMG_D81) return 80;
  if (d->type == IMG_D71 && read_sector(drive, 18, 0) && (sector[3] & 0x80)) return 70;
  return 35;
}

// Reads the sector with the bits of a track, the result is the place of the bits
static uint8_t *bam_bits(uint8_t drive, uint8_t track) {
  if (drives[drive].type == IMG_D81)
    return read_sector(drive, 40, track < 41 ? 1 : 2) ? &sector[0x11 + ((track - 1) % 40) * 6] : NULL;
  if (track > 35) return read_sector(drive, 53, 0) ? &sector[(track - 36) * 3] : NULL;
  return read_sector(drive, 18, 0) ? &sector[track * 4 + 1] : NULL;
}

// Only if it changes something
static bool bam_set(uint8_t drive, uint8_t track, uint8_t sec, bool used) {
  drive_t *d = &drives[drive];
  uint8_t mask = 1 << (sec & 7);
  uint8_t *bits;

  if (!track || track > bam_tracks(drive) || sec >= track_sectors(d, track)) return false;
  bits = bam_bits(drive, track);
  if (!bits || !(bits[sec >> 3] & mask) == used) return false;
  bits[sec >> 3] ^= mask;
  // In the second side of D71 the count of free blocks is in other sector
  if (d->type != IMG_D81 && track > 35) {
    if (!write_back() || !read_sector(drive, 18, 0)) return false;
    bits = &sector[0xdd + track - 36 + 1];
  }
  if (used) bits[-1]--;
  else bits[-1]++;
  return write_back();
}

static bool bam_find(uint8_t drive, uint8_t track, uint8_t start, uint8_t *sec) {
  uint8_t n = track_sectors(&drives[drive], track);
  const uint8_t *bits = bam_bits(drive, track);

  if (!bits) return false;
  for (uint8_t i = 0; i < n; i++) {
    uint8_t t = (start + i) % n;
    if (bits[t >> 3] & (1 << (t & 7))) {
      *sec = t;
      return true;
    }
  }
  return false;
}

static uint8_t dir_track(uint8_t drive) {
  return drives[drive].type == IMG_D81 ? 40 : 18;
}

// A block near the directory for a new file (track 0) or the next one of a file
static bool allocate(uint8_t drive, uint8_t *track, uint8_t *sec) {
  static const uint8_t interleave[] = {0, 10, 6, 1};
  drive_t *d = &drives[drive];
  uint8_t dt = dir_track(drive);
  uint8_t last = bam_tracks(drive);
  uint8_t t = *track, s = 0;

  if (!t) {
    for (uint8_t i = 1; i < last; i++) {
      if (i < dt && bam_find(drive, dt - i, 0, &s)) t = dt - i;
      else if (dt + i <= last && dt + i != 53 && bam_find(drive, dt + i, 0, &s)) t = dt + i;
      else if (dt + i == 53 && d->type == IMG_D81 && bam_find(drive, 53, 0, &s)) t = 53;
      if (t) break;
    }
  } else {
    uint8_t n = track_sectors(d, t);
    uint8_t start = *sec + interleave[d->type];
    int8_t step = t < dt ? -1 : 1;
    uint8_t turns = 0;
    if (start >= n) {
      start -= n;
      if (start) start--;
    }
    while (!bam_find(drive, t, start, &s)) {
      start = 0;
      do {
        t += step;
        if (!t || t > last) {
          // The other side of the directory, and the first one again
          if (++turns == 3) return false;
          step = -step;
          t = dt + step;
        }
      } while (d->type != IMG_D81 && t == 53);
    }
  }
  if (!t || !bam_set(drive, t, s, true)) return false;
  *track = t;
  *sec = s;
  return true;
}

static void free_chain(uint8_t drive, uint8_t track, uint8_t sec) {
  uint16_t limit = drives[drive].size >> 8;

  while (track && limit-- && read_sector(drive, track, sec)) {
    uint8_t t = sector[0], s = sector[1];
    if (!bam_set(drive, track, sec, false)) break;  // it was free, the chain is not good
    track = t;
    sec = s;
  }
}

////////////////// Files to write //////////////////

// A free entry in the directory, that gets other sector when it is full
static bool new_entry(uint8_t drive, channel_t *ch) {
  drive_t *d = &drives[drive];
  uint8_t t, s, next, limit = 255;

  dir_location(d, &t, &s);
  while (limit-- && read_sector(drive, t, s)) {
    ch->dir_track = t;
    ch->dir_sector = s;
    for (ch->dir_entry = 0; ch->dir_entry < 8; ch->dir_entry++)
      if (!sector[ch->dir_entry * 32 + 2]) return true;
    if (sector[0]) {
      t = sector[0];
      s = sector[1];
      continue;
    }
    t = dir_track(drive);
    if (!bam_find(drive, t, s + (d->type == IMG_D81 ? 1 : 3), &next) || !bam_set(drive, t, next, true)) return false;
    memset(ch->buffer, 0, 256);
    ch->buffer[1] = 0xff;
    if (!write_sector(drive, t, next, ch->buffer)) return false;
    if (!read_sector(drive, ch->dir_track, ch->dir_sector)) return false;
    sector[0] = t;
    sector[1] = next;
    if (!write_back()) return false;
    s = next;
  }
  return false;
}

static uint8_t *file_entry(uint8_t drive, channel_t *ch) {
  return read_sector(drive, ch->dir_track, ch->dir_sector) ? &sector[ch->dir_entry * 32] : NULL;
}

static bool write_error(uint8_t drive, channel_t *ch) {
  set_status(&drives[drive], 25, "WRITE ERROR", ch->track, ch->sector);
  ch->ended = true;
  return false;
}

static bool write_end(uint8_t drive, uint8_t track, uint8_t sec) {
  memset(burst.data, 0, 256);
  burst.data[1] = 0xff;
  return write_sector(drive, track, sec, burst.data);
}

static bool write_byte(uint8_t drive, channel_t *ch, uint8_t value) {
  if (ch->ended) return false;
  if (ch->pos == 256) {
    uint8_t t = ch->track, s = ch->sector;
    if (!allocate(drive, &t, &s)) {
      set_status(&drives[drive], 72, "DISK FULL", 0, 0);
      ch->ended = true;
      return false;
    }
    ch->buffer[0] = t;
    ch->buffer[1] = s;
    // The next block could have the link of an old file, it is an end before using it
    if (!write_end(drive, t, s) || !write_sector(drive, ch->track, ch->sector, ch->buffer))
      return write_error(drive, ch);
    memset(ch->buffer, 0, 256);
    ch->track = t;
    ch->sector = s;
    ch->pos = 2;
    ch->blocks++;
  }
  ch->buffer[ch->pos++] = value;
  return true;
}

// The file is good from here. If something failed it stays open in the directory
static void close_write(uint8_t drive, channel_t *ch) {
  bool good = !ch->ended;
  uint8_t *e;

  ch->mode = CH_FREE;
  if (ch->pos == 2) ch->buffer[ch->pos++] = '\r';
  ch->buffer[0] = 0;
  ch->buffer[1] = ch->pos - 1;
  if (!write_sector(drive, ch->track, ch->sector, ch->buffer)) {
    write_error(drive, ch);
    return;
  }
  if (!good && ch->old_track) {  // the old file stays, not the new one
    free_chain(drive, ch->first_track, ch->first_sector);
    return;
  }
  if (!(e = file_entry(drive, ch))) return;
  e[2] = ch->type | (good ? 0x80 : 0);
  e[3] = ch->first_track;
  e[4] = ch->first_sector;
  e[30] = ch->blocks;
  e[31] = ch->blocks >> 8;
  if (write_back() && ch->old_track) free_chain(drive, ch->old_track, ch->old_sector);
}

////////////////// Channels //////////////////

static channel_t *get_channel(drive_t *d, uint8_t sa) {
  for (uint8_t i = 0; i < CHANNELS; i++)
    if (d->ch[i].mode != CH_FREE && d->ch[i].sa == sa) return &d->ch[i];
  return NULL;
}

static void close_channel(drive_t *d, uint8_t sa) {
  channel_t *ch = get_channel(d, sa);
  if (!ch) return;
  if (ch->mode == CH_WRITE) close_write(d - drives, ch);
  ch->mode = CH_FREE;
}

static void close_all(drive_t *d) {
  for (uint8_t i = 0; i < CHANNELS; i++) {
    if (d->ch[i].mode == CH_WRITE) close_write(d - drives, &d->ch[i]);
    d->ch[i].mode = CH_FREE;
  }
}

static void start_file(channel_t *ch, uint8_t drive, uint8_t track, uint8_t sec) {
  ch->mode = CH_FILE;
  ch->track = track;
  ch->sector = sec;
  ch->pos = 2;
  ch->blocks = drives[drive].size >> 8;
  ch->ended = !read_sector(drive, track, sec) || (!sector[0] && sector[1] < 2);
}

static const char letters[] = "DSPURC";
static uint8_t found_track, found_sector, found_entry; // place in the directory of the last file found

static bool find_file(uint8_t drive, const uint8_t *pattern, char type, uint8_t *track, uint8_t *sec) {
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
      found_track = t;
      found_sector = s;
      found_entry = i;
      return true;
    }
    t = sector[0];
    s = sector[1];
  }
  return false;
}

// The 1581 runs the USR file COPYRIGHT CBM 86 after a reset. In the CP/M disks,
// that have the CP/M directory in the boot sector, it changes the next sector
// read when it is 1,0: LDX #track, STX $0B,Y, LDX #sector, STX $0C,Y
static void autoboot_sector(uint8_t drive, uint8_t *track, uint8_t *sec) {
  const uint8_t *code = &sector[0x36];
  uint8_t t, s;

  if (!find_file(drive, (const uint8_t *)"COPYRIGHT CBM 86", 'U', &t, &s) || !read_sector(drive, t, s)) return;
  if (code[0] != 0xa2 || code[2] != 0x96 || code[3] != 0x0b ||
      code[4] != 0xa2 || code[6] != 0x96 || code[7] != 0x0c) return;
  *track = code[1];
  *sec = code[5];
}

// For the direct access commands
static bool read_block(uint8_t drive, uint8_t track, uint8_t sec) {
  if (drives[drive].autoboot && track == 1 && !sec) autoboot_sector(drive, &track, &sec);
  return read_sector(drive, track, sec);
}

// A new file, one to replace or one to continue
static void open_write(uint8_t drive, channel_t *ch, const uint8_t *name, char type, char mode, bool replace) {
  drive_t *d = &drives[drive];
  uint8_t t = 0, s = 0, *e;
  bool exists;

  if (!d->writable) {
    set_status(d, 26, "WRITE PROTECT ON", 0, 0);
    return;
  }
  if (!name[0] || strpbrk((const char *)name, "*?")) {
    set_status(d, name[0] ? 33 : 34, "SYNTAX ERROR", 0, 0);
    return;
  }
  exists = find_file(drive, name, 0, &t, &s);
  if (mode == 'A' && !exists) {
    set_status(d, 62, "FILE NOT FOUND", 0, 0);
    return;
  }
  if (exists) {
    ch->dir_track = found_track;
    ch->dir_sector = found_sector;
    ch->dir_entry = found_entry;
    e = file_entry(drive, ch);
    ch->type = e[2] & 7;
    ch->blocks = e[30] | e[31] << 8;
    if (mode != 'A' && !replace) {
      set_status(d, 63, "FILE EXISTS", 0, 0);
      return;
    }
    if ((e[2] & 0x40) || ch->type > 3 || (mode == 'A' && !(e[2] & 0x80))) {
      set_status(d, 60, "WRITE FILE OPEN", 0, 0);
      return;
    }
  }

  ch->ended = false;
  ch->back = 0;
  ch->old_track = 0;
  if (mode == 'A') {
    uint16_t limit = d->size >> 8;
    ch->first_track = ch->track = t;
    ch->first_sector = ch->sector = s;
    while (limit-- && read_sector(drive, ch->track, ch->sector) && sector[0]) {
      ch->track = sector[0];
      ch->sector = sector[1];
    }
    if (!read_sector(drive, ch->track, ch->sector) || sector[0]) {
      set_status(d, 66, "ILLEGAL TRACK OR SECTOR", ch->track, ch->sector);
      return;
    }
    memcpy(ch->buffer, sector, 256);
    ch->pos = sector[1] + 1;
    if (ch->pos < 2) ch->pos = 2;
    ch->mode = CH_WRITE;
    return;
  }

  ch->type = type == 'S' ? 1 : type == 'U' ? 3 : 2;
  if (exists) {
    ch->old_track = t;
    ch->old_sector = s;
  } else if (!new_entry(drive, ch)) {
    set_status(d, 72, "DISK FULL", 0, 0);
    return;
  }
  ch->track = ch->sector = 0;
  if (!allocate(drive, &ch->track, &ch->sector)) {
    set_status(d, 72, "DISK FULL", 0, 0);
    return;
  }
  ch->first_track = ch->track;
  ch->first_sector = ch->sector;
  ch->blocks = 1;
  ch->pos = 2;
  memset(ch->buffer, 0, 256);
  if (!write_end(drive, ch->track, ch->sector)) {
    write_error(drive, ch);
    return;
  }
  if (!exists) {
    if (!(e = file_entry(drive, ch))) return;
    memset(&e[2], 0, 30);
    e[2] = ch->type;
    e[3] = ch->track;
    e[4] = ch->sector;
    memset(&e[5], 0xa0, NAME_LEN);
    memcpy(&e[5], name, strlen((const char *)name));
    if (!write_back()) {
      write_error(drive, ch);
      return;
    }
  }
  ch->mode = CH_WRITE;
}

static void open_channel(void) {
  drive_t *d = &drives[cur];
  channel_t *ch = NULL;
  uint8_t pattern[NAME_LEN + 1];
  uint8_t *name = input, *p;
  uint8_t i, len, track, sec;
  char type = 0, mode = cur_sa == 1 ? 'W' : 'R';
  bool replace = false;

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
      if (p[1] == 'W' || p[1] == 'A' || p[1] == 'R') mode = p[1];
      else if (p[1] != 'M') type = p[1];
    }
    len = i;
  }

  bool directory = (name[0] == '$');
  if (directory) { name++; len--; }
  if (!directory && len && name[0] == '@') { name++; len--; replace = true; }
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
  } else if (mode != 'R') {
    open_write(cur, ch, pattern, type ? type : cur_sa == 1 ? 'P' : 'S', mode, replace);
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

////////////////// Disk commands //////////////////

// Next name of a list: "0:NAME,NAME2". The result is what follows
static const uint8_t *get_name(const uint8_t *p, const uint8_t *end, uint8_t *name) {
  uint8_t len = 0;

  memset(name, 0, NAME_LEN + 1);
  for (const uint8_t *q = p; q < end && *q != ',' && *q != '='; q++)
    if (*q == ':') p = q + 1;
  while (p < end && *p != ',' && *p != '=') {
    if (len < NAME_LEN) name[len++] = *p;
    p++;
  }
  return p;
}

static void scratch(uint8_t drive, const uint8_t *p, const uint8_t *end) {
  uint8_t name[NAME_LEN + 1], t, s, count = 0;

  while (p < end) {
    uint8_t limit = 255;
    p = get_name(p, end, name) + 1;
    if (!name[0]) continue;
    dir_location(&drives[drive], &t, &s);
    while (t && limit-- && read_sector(drive, t, s)) {
      for (uint8_t i = 0; i < 8 && read_sector(drive, t, s); i++) {
        uint8_t *e = &sector[i * 32];
        uint8_t type = e[2] & 7, ft = e[3], fs = e[4], st = e[21], ss = e[22];
        if (!e[2] || (e[2] & 0x40) || type > 4 || !match(name, &e[5])) continue;
        e[2] = 0;
        if (!write_back()) {
          set_status(&drives[drive], 25, "WRITE ERROR", t, s);
          return;
        }
        free_chain(drive, ft, fs);
        if (type == 4) free_chain(drive, st, ss);
        count++;
      }
      if (!read_sector(drive, t, s)) break;
      t = sector[0];
      s = sector[1];
    }
  }
  set_status(&drives[drive], 1, " FILES SCRATCHED", count % 100, 0);
}

static void rename_file(uint8_t drive, const uint8_t *p, const uint8_t *end) {
  uint8_t to[NAME_LEN + 1], from[NAME_LEN + 1], t, s;
  drive_t *d = &drives[drive];

  p = get_name(p, end, to);
  if (p == end || *p != '=') to[0] = 0;
  else get_name(p + 1, end, from);
  if (!to[0] || !from[0] || strpbrk((char *)to, "*?")) set_status(d, 30, "SYNTAX ERROR", 0, 0);
  else if (find_file(drive, to, 0, &t, &s)) set_status(d, 63, "FILE EXISTS", 0, 0);
  else if (!find_file(drive, from, 0, &t, &s)) set_status(d, 62, "FILE NOT FOUND", 0, 0);
  else {
    memset(&sector[found_entry * 32 + 5], 0xa0, NAME_LEN);
    memcpy(&sector[found_entry * 32 + 5], to, strlen((char *)to));
    if (!write_back()) set_status(d, 25, "WRITE ERROR", 0, 0);
  }
}

static channel_t *free_channel(drive_t *d) {
  for (uint8_t i = 0; i < CHANNELS; i++)
    if (d->ch[i].mode == CH_FREE) return &d->ch[i];
  return NULL;
}

// One or more files in a new one
static void copy_files(uint8_t drive, const uint8_t *p, const uint8_t *end) {
  uint8_t to[NAME_LEN + 1], from[NAME_LEN + 1], t, s;
  drive_t *d = &drives[drive];
  channel_t *out, *in;
  const uint8_t *q;

  p = get_name(p, end, to);
  if (p == end || *p != '=') {
    set_status(d, 30, "SYNTAX ERROR", 0, 0);
    return;
  }
  for (q = p; q < end;) {
    q = get_name(q + 1, end, from);
    if (!find_file(drive, from, 0, &t, &s)) {
      set_status(d, 62, "FILE NOT FOUND", 0, 0);
      return;
    }
  }
  get_name(p + 1, end, from);
  find_file(drive, from, 0, &t, &s);
  if (!(out = free_channel(d))) {
    set_status(d, 70, "NO CHANNEL", 0, 0);
    return;
  }
  open_write(drive, out, to, letters[sector[found_entry * 32 + 2] & 7], 'W', false);
  if (out->mode != CH_WRITE) return;
  if ((in = free_channel(d))) {
    for (q = p; q < end && !out->ended;) {
      q = get_name(q + 1, end, from);
      if (!find_file(drive, from, 0, &t, &s)) continue;
      start_file(in, drive, t, s);
      while (!in->ended && write_byte(drive, out, next_byte(in)));
      in->mode = CH_FREE;
    }
  } else {
    set_status(d, 70, "NO CHANNEL", 0, 0);
    out->ended = true;
  }
  close_write(drive, out);
}

static bool fill(uint8_t drive, uint8_t track, uint8_t last, uint8_t value) {
  memset(burst.data, value, 256);
  for (; track <= last; track++)
    for (uint8_t s = 0; s < track_sectors(&drives[drive], track); s++)
      if (!write_sector(drive, track, s, burst.data)) return false;
  return true;
}

// Writes the BAM from a map of 5 bytes for each track, a bit for each free sector
static bool write_bam(uint8_t drive, const uint8_t *map, uint8_t tracks) {
  drive_t *d = &drives[drive];

  for (uint8_t t = 1; t <= tracks; t++) {
    const uint8_t *m = &map[(t - 1) * 5];
    uint8_t *bits = bam_bits(drive, t);
    uint8_t count = 0;
    if (!bits) return false;
    for (uint8_t s = 0; s < 40; s++) count += (m[s >> 3] >> (s & 7)) & 1;
    memcpy(bits, m, d->type == IMG_D81 ? 5 : 3);
    if (d->type == IMG_D81 || t < 36) bits[-1] = count;
    if (!write_back()) return false;
    if (d->type != IMG_D81 && t > 35) {
      if (!read_sector(drive, 18, 0)) return false;
      sector[0xdd + t - 36] = count;
      if (!write_back()) return false;
    }
  }
  return true;
}

// A map with everything free except the BAM and the header
static uint8_t *new_map(uint8_t drive, uint8_t tracks) {
  drive_t *d = &drives[drive];
  uint8_t *map = calloc(80, 5);

  if (!map) return NULL;
  for (uint8_t t = 1; t <= tracks; t++)
    for (uint8_t s = 0; s < track_sectors(d, t); s++) {
      if (t == dir_track(drive) && s < (d->type == IMG_D81 ? 3 : 1)) continue;
      if (d->type == IMG_D71 && t == 53) continue;
      map[(t - 1) * 5 + (s >> 3)] |= 1 << (s & 7);
    }
  return map;
}

static bool map_take(uint8_t *map, uint8_t t, uint8_t s) {
  uint8_t *m = &map[(t - 1) * 5 + (s >> 3)];
  if (!(*m & (1 << (s & 7)))) return false;
  *m &= ~(1 << (s & 7));
  return true;
}

// Without identification only the directory is new
static void format(uint8_t drive, const uint8_t *p, const uint8_t *end) {
  drive_t *d = &drives[drive];
  uint8_t name[NAME_LEN + 1], id[2];
  uint8_t dt = dir_track(drive), t, s;
  uint8_t tracks = d->type == IMG_D81 ? 80 : d->type == IMG_D71 ? 70 : 35;
  uint8_t *data = burst.data;   // the stack is small
  uint8_t *map;
  bool ok, d81 = d->type == IMG_D81;

  p = get_name(p, end, name);
  if (!name[0]) {
    set_status(d, 34, "SYNTAX ERROR", 0, 0);
    return;
  }
  if (p < end && *p == ',') {
    id[0] = p + 1 < end ? p[1] : 0xa0;
    id[1] = p + 2 < end ? p[2] : 0xa0;
    ok = fill(drive, 1, d->tracks, 0);
  } else {
    ok = read_sector(drive, dt, 0);
    memcpy(id, &sector[d81 ? 0x16 : 0xa2], 2);
  }

  memset(data, 0, 256);
  data[0] = dt;
  data[1] = d81 ? 3 : 1;
  data[2] = d81 ? 'D' : 'A';
  data[3] = d->type == IMG_D71 ? 0x80 : 0;
  p = name;
  memset(&data[d81 ? 0x04 : 0x90], 0xa0, d81 ? 25 : 27);
  for (uint8_t i = 0; i < NAME_LEN && name[i]; i++) data[(d81 ? 0x04 : 0x90) + i] = name[i];
  memcpy(&data[d81 ? 0x16 : 0xa2], id, 2);
  data[d81 ? 0x19 : 0xa5] = d81 ? '3' : '2';
  data[d81 ? 0x1a : 0xa6] = d81 ? 'D' : 'A';
  ok = ok && write_sector(drive, dt, 0, data);
  if (d81) {
    data[0x1b] = data[0x1c] = 0xa0;
    ok = ok && write_sector(drive, dt, 0, data);
    memset(data, 0, 256);
    for (s = 1; s < 3; s++) {
      data[0] = s == 1 ? dt : 0;
      data[1] = s == 1 ? 2 : 0xff;
      data[2] = 'D';
      data[3] = 0xbb;
      data[4] = id[0];
      data[5] = id[1];
      data[6] = 0xc0;
      ok = ok && write_sector(drive, dt, s, data);
    }
  } else if (d->type == IMG_D71) {
    memset(data, 0, 256);
    ok = ok && write_sector(drive, 53, 0, data);
  }
  memset(data, 0, 256);
  data[1] = 0xff;
  dir_location(d, &t, &s);
  ok = ok && write_sector(drive, t, s, data);
  map = new_map(drive, tracks);
  if (map) {
    map_take(map, t, s);
    ok = ok && write_bam(drive, map, tracks);
    free(map);
  }
  if (!ok || !map) set_status(d, 25, "WRITE ERROR", 0, 0);
}

static bool map_chain(uint8_t drive, uint8_t *map, uint8_t tracks, uint8_t t, uint8_t s) {
  while (t) {
    if (t > tracks || !read_sector(drive, t, s) || !map_take(map, t, s)) return false;
    t = sector[0];
    s = sector[1];
  }
  return true;
}

// The count of blocks of a file can be old if the power went off
static bool correct_blocks(uint8_t drive, uint8_t dir_t, uint8_t dir_s, uint8_t entry) {
  const uint8_t *e = &sector[entry * 32];
  uint16_t blocks = e[30] | e[31] << 8, count = 0;
  uint8_t t = e[3], s = e[4];

  if (!(e[2] & 7) || (e[2] & 7) > 3) return true;
  for (; t && read_sector(drive, t, s); count++) {
    t = sector[0];
    s = sector[1];
  }
  if (count == blocks) return true;
  if (!read_sector(drive, dir_t, dir_s)) return false;
  sector[entry * 32 + 30] = count;
  sector[entry * 32 + 31] = count >> 8;
  return write_back();
}

// Makes the BAM again from the files. The files that were not closed disappear
static void validate(uint8_t drive) {
  drive_t *d = &drives[drive];
  uint8_t tracks = bam_tracks(drive), t, s, limit = 255;
  uint8_t *map = new_map(drive, tracks);
  bool ok = map != NULL;

  dir_location(d, &t, &s);
  ok = ok && map_chain(drive, map, tracks, t, s);
  while (ok && t && limit-- && read_sector(drive, t, s)) {
    for (uint8_t i = 0; i < 8 && ok && read_sector(drive, t, s); i++) {
      const uint8_t *e = &sector[i * 32];
      uint8_t type = e[2] & 7, ft = e[3], fs = e[4], st = e[21], ss = e[22];
      uint16_t blocks = e[30] | e[31] << 8;
      if (!(e[2] & 0x80)) continue;
      if (type == 5) {          // partition
        while (blocks-- && ok) {
          ok = ft && ft <= tracks && map_take(map, ft, fs);
          if (++fs == track_sectors(d, ft)) { fs = 0; ft++; }
        }
      } else {
        ok = map_chain(drive, map, tracks, ft, fs);
        if (ok && type == 4) ok = map_chain(drive, map, tracks, st, ss);
      }
    }
    if (!read_sector(drive, t, s)) break;
    t = sector[0];
    s = sector[1];
  }
  // Nothing was written until here
  if (!ok) {
    set_status(d, 71, "DIR ERROR", 0, 0);
  } else {
    dir_location(d, &t, &s);
    limit = 255;
    while (ok && t && limit-- && read_sector(drive, t, s)) {
      bool changed = false;
      for (uint8_t i = 0; i < 8; i++)
        if (sector[i * 32 + 2] && !(sector[i * 32 + 2] & 0x80)) {
          sector[i * 32 + 2] = 0;
          changed = true;
        }
      if (changed) ok = write_back();
      for (uint8_t i = 0; i < 8 && ok && read_sector(drive, t, s); i++) ok = correct_blocks(drive, t, s, i);
      if (!ok || !read_sector(drive, t, s)) break;
      t = sector[0];
      s = sector[1];
    }
    if (!ok || !write_bam(drive, map, tracks)) set_status(d, 25, "WRITE ERROR", 0, 0);
  }
  free(map);
}

// The command is in input, p is after the name of the command
static void disk_command(uint8_t c0) {
  drive_t *d = &drives[cur];
  const uint8_t *p = input, *end = &input[input_len];

  if (!d->writable) {
    set_status(d, 26, "WRITE PROTECT ON", 0, 0);
    return;
  }
  if (c0 == 'V') {
    close_all(d);
    validate(cur);
    return;
  }
  while (p < end && *p != ':') p++;
  if (p == end) {
    set_status(d, 34, "SYNTAX ERROR", 0, 0);
    return;
  }
  p++;
  if (c0 == 'S') scratch(cur, p, end);
  else if (c0 == 'R') rename_file(cur, p, end);
  else if (c0 == 'C') copy_files(cur, p, end);
  else {
    close_all(d);
    format(cur, p, end);
  }
}

////////////////// Burst commands //////////////////

static uint8_t burst_status(uint8_t code) {
  // In the 1581 without errors is 0, and bit 5 is for sectors of 512 bytes. Bit 7 is
  // not set: for CP/M it is a disk of other computer
  if (drives[burst.drive].type == IMG_D81) return 0x20 | (code == 1 ? 0 : code);
  return code;
}

static void burst_end(void) {
  if (burst.file) burst.file->mode = CH_FREE;
  burst.file = NULL;
  burst.mode = BURST_NONE;
}

// The second half of the block is only in D81
static bool burst_locate(uint8_t half, uint8_t *track, uint8_t *sec) {
  *track = burst.track + (burst.side && burst.track < 36 ? 35 : 0);
  *sec = burst.sector;
  if (drives[burst.drive].type != IMG_D81) return true;
  *track = burst.track + 1;
  *sec = (burst.sector - 1) * 2 + burst.side * 20 + half;
  return burst.sector && burst.sector <= 10;
}

static bool burst_read(uint8_t half) {
  uint8_t t, s;
  return burst_locate(half, &t, &s) && read_sector(burst.drive, t, s);
}

static void burst_next(void) {
  drive_t *d = &drives[burst.drive];
  uint8_t n = d->type == IMG_D81 ? 11 : track_sectors(d, burst.track);

  // CP/M expects the 5 of its disks in the 1571
  burst.sector += burst.interleave ? burst.interleave : d->type == IMG_D81 ? 1 : 5;
  if (burst.sector >= n) burst.sector -= d->type == IMG_D81 ? 10 : n;
}

static void burst_write(uint8_t value) {
  uint8_t t, s;

  burst.data[burst.pos++ & 0xff] = value;
  if (burst.pos & 0xff) return;
  if (!burst_locate((burst.pos >> 8) - 1, &t, &s) || !write_sector(burst.drive, t, s, burst.data)) burst.failed = true;
}

// The status and what goes before the data of the next block
static void burst_block(void) {
  burst.head_len = 1;
  burst.head_pos = 0;
  burst.pos = burst.end = 0;

  if (burst.mode == BURST_SECTORS) {
    if (!burst_read(0)) {
      burst.mode = BURST_HEAD;  // ends with the error
      burst.head[0] = burst_status(2);
      return;
    }
    burst.head[0] = burst_status(1);
    burst.end = drives[burst.drive].type == IMG_D81 ? 512 : 256;
  } else if (burst.mode == BURST_FILE) {
    channel_t *ch = burst.file;
    if (!ch->blocks-- || !read_sector(burst.drive, ch->track, ch->sector)) {
      burst.mode = BURST_HEAD;
      burst.head[0] = 2;
      return;
    }
    burst.head[0] = 0;
    burst.pos = 2;
    burst.end = 256;
    if (!sector[0]) {
      burst.end = sector[1] + 1;
      // The computer takes the address and a byte at least
      if (burst.end < (burst.first ? 5 : 2)) burst.end = burst.first ? 5 : 2;
      burst.head[0] = 0x1f;
      // Without the load address
      burst.head[1] = burst.end - (burst.first ? 4 : 2);
      burst.head_len = 2;
    }
    burst.first = false;
  }
}

static uint8_t burst_byte(void) {
  uint8_t c;

  if (burst.head_pos < burst.head_len) {
    c = burst.head[burst.head_pos++];
    if (burst.mode == BURST_HEAD && burst.head_pos == burst.head_len) burst.done = true;
    return c;
  }

  if (burst.mode == BURST_SECTORS) {
    burst_read(burst.pos >> 8);
    c = sector[burst.pos++ & 0xff];
    if (burst.pos < burst.end) return c;
    if (!--burst.count) {
      burst.done = true;
      return c;
    }
    burst_next();
  } else {
    channel_t *ch = burst.file;
    read_sector(burst.drive, ch->track, ch->sector);
    c = sector[burst.pos++];
    if (burst.pos < burst.end) return c;
    if (!sector[0]) {
      burst.done = true;
      return c;
    }
    ch->track = sector[0];
    ch->sector = sector[1];
  }
  burst_block();
  return c;
}

static void burst_command(void) {
  drive_t *d = &drives[cur];
  uint8_t c = input[2];
  uint8_t track, sec;

  burst_end();
  memset(burst.head, 0, sizeof(burst.head));
  burst.drive = cur;
  burst.done = false;
  burst.head_pos = 0;
  burst.head_len = 1;
  burst.head[0] = burst_status(1);

  if ((c & 0x1f) == 0x1f) {     // load a file
    uint8_t pattern[NAME_LEN + 1] = {0};
    uint8_t len = input_len - 3;
    const uint8_t *name = &input[3];
    if (len > 1 && name[1] == ':') { name += 2; len -= 2; }
    memcpy(pattern, name, len > NAME_LEN ? NAME_LEN : len);
    burst.mode = BURST_HEAD;
    burst.head[0] = 2;
    if (!find_file(cur, pattern, c & 0x80 ? 0 : 'P', &track, &sec)) {
      set_status(d, 62, "FILE NOT FOUND", 0, 0);
      return;
    }
    for (uint8_t i = 0; i < CHANNELS && !burst.file; i++)
      if (d->ch[i].mode == CH_FREE) burst.file = &d->ch[i];
    if (!burst.file) {
      set_status(d, 70, "NO CHANNEL", 0, 0);
      return;
    }
    start_file(burst.file, cur, track, sec);
    burst.file->sa = 0xff;
    burst.mode = BURST_FILE;
    burst.first = true;
    burst_block();
    return;
  }

  burst.side = (c >> 4) & 1;
  burst.mode = BURST_HEAD;
  switch (c & 0x0e) {
    case 0x00:                  // read sectors
    case 0x02:                  // write sectors
      burst.track = input_len > 3 ? input[3] : 0;
      burst.sector = input_len > 4 ? input[4] : 0;
      burst.count = input_len > 5 && input[5] ? input[5] : 1;
      if (c & 0x02) {
        burst.mode = BURST_WRITE;
        burst.pos = 0;
        burst.failed = false;
        if (!d->writable) set_status(d, 26, "WRITE PROTECT ON", 0, 0);
      } else {
        burst.mode = BURST_SECTORS;
        burst_block();
      }
      break;
    case 0x06:                  // format
      if (!d->writable) {
        burst.head[0] = burst_status(8);
        set_status(d, 26, "WRITE PROTECT ON", 0, 0);
      } else {
        close_all(d);
        if (!fill(cur, 1, d->tracks, d->type == IMG_D81 ? 0xe5 : 0)) burst.head[0] = burst_status(7);
      }
      break;
    case 0x08:                  // sector interleave
      burst.interleave = input_len > 3 ? input[3] & 0x0f : 0;
      burst.mode = BURST_NONE;
      break;
    case 0x0a:                  // disk format
      if (d->type == IMG_D81) {
        burst.head[1] = burst.head[0];
        burst.head[2] = 10;     // sectors, track, first and last sector, interleave
        burst.head[3] = input_len > 3 ? input[3] : 0;
        burst.head[4] = 1;
        burst.head[5] = 10;
        burst.head[6] = 1;
        burst.head_len = 7;
      }
      break;
    case 0x0e:
      burst.mode = BURST_NONE;
      break;
  }
}

static void write_block(drive_t *d, channel_t *ch, uint8_t track, uint8_t sec) {
  if (!d->writable) set_status(d, 26, "WRITE PROTECT ON", 0, 0);
  else if (!write_sector(cur, track, sec, ch->buffer))
    set_status(d, 66, "ILLEGAL TRACK OR SECTOR", track % 100, sec % 100);
}

// B-A and B-F, with the next free block when it is not free
static void block_command(drive_t *d, bool allocate_it, uint8_t track, uint8_t sec) {
  uint8_t s = 0;

  if (!d->writable) {
    set_status(d, 26, "WRITE PROTECT ON", 0, 0);
  } else if (!track || track > bam_tracks(cur) || sec >= track_sectors(d, track)) {
    set_status(d, 66, "ILLEGAL TRACK OR SECTOR", track % 100, sec % 100);
  } else if (!bam_set(cur, track, sec, allocate_it) && allocate_it) {
    uint8_t last = bam_tracks(cur);
    while (!bam_find(cur, track, sec, &s) || s < sec) {
      sec = 0;
      if (++track > last) {
        set_status(d, 65, "NO BLOCK", 0, 0);
        return;
      }
    }
    set_status(d, 65, "NO BLOCK", track, s);
  }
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

  if (input_len > 2 && input[0] == 'U' && input[1] == '0' && input[2] != '>') {
    status_ok(d);
    burst_command();
    return;
  }

  while (input_len && input[input_len - 1] == '\r') input_len--;
  if (!input_len) return;
  c0 = input[0];
  c2 = input_len > 2 ? input[2] : 0;

  status_ok(d);
  if (c0 == 'I') {
    sector_drive = 0xff;
    if (d->type == IMG_D81 && read_sector(cur, 40, 1) && (sector[7] & 0x80)) {
      status_version(d);
      d->autoboot = true;
    }
  } else if (c0 == 'U' && input_len > 1) {
    switch (input[1]) {
      case '1': case 'A':
        if (get_numbers(&input[2], v, 4) < 4) {
          set_status(d, 30, "SYNTAX ERROR", 0, 0);
        } else if (!(ch = get_channel(d, v[0])) || ch->mode != CH_BUFFER) {
          set_status(d, 70, "NO CHANNEL", 0, 0);
        } else if (!read_block(cur, v[2], v[3])) {
          set_status(d, 66, "ILLEGAL TRACK OR SECTOR", v[2] % 100, v[3] % 100);
        } else {
          memcpy(ch->buffer, sector, 256);
          ch->pos = 0;
          ch->end = 256;
        }
        break;
      case '2': case 'B':
        if (get_numbers(&input[2], v, 4) < 4) {
          set_status(d, 30, "SYNTAX ERROR", 0, 0);
        } else if (!(ch = get_channel(d, v[0])) || ch->mode != CH_BUFFER) {
          set_status(d, 70, "NO CHANNEL", 0, 0);
        } else {
          write_block(d, ch, v[2], v[3]);
        }
        break;
      case '9': case 'I': case ':': case 'J':
        if (input_len > 2 && (c2 == '+' || c2 == '-')) break;   // bus speed
        reset_drive(d);
        status_version(d);
        if (input[1] == ':' || input[1] == 'J') d->autoboot = (d->type == IMG_D81);
        break;
      case '0':
        break;                  // modes of the 1571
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
    } else if (!read_block(cur, v[2], v[3])) {
      set_status(d, 66, "ILLEGAL TRACK OR SECTOR", v[2] % 100, v[3] % 100);
    } else {
      memcpy(ch->buffer, sector, 256);
      ch->pos = 1;
      ch->end = sector[0] + 1;
    }
  } else if (c0 == 'B' && input_len > 2 && c2 == 'W') {
    if (get_numbers(&input[3], v, 4) < 4 || !(ch = get_channel(d, v[0])) || ch->mode != CH_BUFFER) {
      set_status(d, 70, "NO CHANNEL", 0, 0);
    } else {
      ch->buffer[0] = ch->pos - 1;
      write_block(d, ch, v[2], v[3]);
    }
  } else if (c0 == 'B' && input_len > 2 && (c2 == 'A' || c2 == 'F')) {
    if (get_numbers(&input[3], v, 3) < 3) set_status(d, 30, "SYNTAX ERROR", 0, 0);
    else block_command(d, c2 == 'A', v[1], v[2]);
  } else if (c0 == 'S' || c0 == 'N' || c0 == 'R' || c0 == 'C' || c0 == 'V') {
    disk_command(c0);
  } else {
    set_status(d, 31, "SYNTAX ERROR", 0, 0);
  }
}

////////////////// Bus //////////////////

static void talk_burst(uint8_t id) {
  uint8_t frame[3 + CHUNK];
  uint8_t n = 0;

  if (burst.mode == BURST_WRITE) {
    frame[3 + n++] = burst_status(!drives[burst.drive].writable ? 8 : burst.failed ? 7 : 1);
    burst.done = true;
    burst.pos = 0;
    burst.failed = false;
    burst_next();
  }
  while (n < CHUNK && !burst.done) frame[3 + n++] = burst_byte();

  frame[0] = CBMDOS_TX_DATA;
  frame[1] = id;
  frame[2] = burst.done;
  if (n) io->send(frame, n + 3);

  if (burst.mode == BURST_WRITE && --burst.count) {
    uint8_t next[3] = {CBMDOS_TX_BURST_RX, id, burst_status(0) ? 2 : 1};
    burst.done = false;
    io->send(next, sizeof(next));
  }
}

static void talk(uint8_t id) {
  drive_t *d = &drives[cur];
  uint8_t frame[3 + CHUNK];
  uint8_t n = 0;
  bool last = false;

  if (burst.mode != BURST_NONE) {
    talk_burst(id);
    return;
  }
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

  if (burst.mode != BURST_NONE) {
    burst_end();
    sent = 0;
    return;
  }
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
        burst_end();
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
        if (cur_sa == COMMAND_SA) close_all(&drives[cur]);
        else close_channel(&drives[cur], cur_sa);
      }
  }
}

static void send_devices(void) {
  uint8_t frame[2] = {CBMDOS_TX_DEVICES, 0x80};  // with burst commands
  for (uint8_t i = 0; i < CBMDOS_DRIVES; i++)
    if (drives[i].type != IMG_NONE) frame[1] |= 1 << i;
  io->send(frame, sizeof(frame));
}

void cbmdos_message(uint8_t type, uint8_t value) {
  channel_t *ch;

  switch (type) {
    case CBMDOS_MSG_RESET:
      burst_end();
      for (uint8_t i = 0; i < CBMDOS_DRIVES; i++) {
        reset_drive(&drives[i]);
        if (drives[i].type != IMG_NONE) status_version(&drives[i]);
        drives[i].autoboot = (drives[i].type == IMG_D81);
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
      if (burst.mode == BURST_WRITE) {
        burst_write(value);
        break;
      }
      if (opening || cur_sa == COMMAND_SA) {
        if (input_len < INPUT_LEN) input[input_len++] = value;
      } else if ((ch = get_channel(&drives[cur], cur_sa)) && ch->mode == CH_BUFFER) {
        ch->buffer[ch->pos & 0xff] = value;
        ch->pos = (ch->pos + 1) & 0xff;
      } else if (ch && ch->mode == CH_WRITE) {
        write_byte(cur, ch, value);
      }
      break;

    case CBMDOS_MSG_REQUEST:
      talk(value);
      break;

    case CBMDOS_MSG_BURST:
      if (burst.mode != BURST_NONE) {
        uint8_t frame[3] = {CBMDOS_TX_BURST, value, burst_status(0) ? 2 : 1};
        if (burst.mode == BURST_WRITE) frame[0] = CBMDOS_TX_BURST_RX;
        io->send(frame, burst.mode == BURST_WRITE ? 3 : 2);
      }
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
  memset(&burst, 0, sizeof(burst));
  opening = false;
  input_len = 0;
  credit = 0;
  sent = 0;
  return true;
}

void cbmdos_mount(uint8_t drive, uint32_t size, bool writable) {
  drive_t *d;

  if (drive >= CBMDOS_DRIVES) return;
  d = &drives[drive];
  reset_drive(d);
  burst_end();
  sector_drive = 0xff;
  d->size = size;
  d->writable = writable;
  d->autoboot = false;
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

#endif // HAVE_IEC
