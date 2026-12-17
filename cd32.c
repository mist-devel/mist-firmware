#include <string.h>
#include <stdio.h>
#include <stdarg.h>

#include "hardware.h"
#include "spi.h"
#include "osd.h"
#include "fat_compat.h"
#include "config.h"
#include "hdd.h"
#include "idxfile.h"
#include "cue_parser.h"
#include "menu-minimig.h"
#include "akiko_drive.h"
#include "cd32.h"

static signed char cd32_slot = -1;
static char    cd32_name[32];
static char    cd32_disc;
static char    cd32_on;
#ifdef CD32_SHARED_BUFFERS
#define nvram sector_buffer
#else
static unsigned char nvram[AK_NVRAM_BYTES] __attribute__ ((aligned(4)));
#endif
static unsigned long nvram_timer;
static unsigned long ctrl_timer;
static char    nvram_pending;

char cd32_supported(void) { return (minimig_ver_caps & MINIMIG_CAP_CD32) != 0; }
char cd32_only(void)      { return (minimig_ver_caps & MINIMIG_CAP_CD32ONLY) != 0; }
char cd32_mode(void)      { return cd32_supported() && (config.cd32mode || cd32_only()); }
char cd32_mounted(void)   { return cd32_disc; }
const char *cd32_image_name(void) { return cd32_name; }

char cd32_turbo_ok(void)  { return !(minimig_ver_caps & MINIMIG_CAP_CE020); }
char cd32_tf328_ok(void)  { return (minimig_ver_caps & MINIMIG_CAP_TF328) != 0; }
char cd32_tf330_ok(void)  { return (minimig_ver_caps & MINIMIG_CAP_TF330) != 0; }
unsigned char cd32_exp(void) {
	if (config.cd32exp == 1 && cd32_tf328_ok()) return 1;
	if (config.cd32exp == 2 && cd32_tf330_ok()) return 2;
	return 0;
}
unsigned char cd32_cpu(unsigned char cpu)           { return !cd32_mode() ? cpu : cd32_exp() == 2 ? 0x0d : (unsigned char)(0x02 | (cd32_turbo_ok() ? 0x08 : 0)); }
unsigned char cd32_chipset(unsigned char chipset)   { return cd32_mode() ? (unsigned char)((chipset & (CONFIG_TURBO | CONFIG_NTSC)) | CONFIG_AGA | CONFIG_ECS) : chipset; }
unsigned char cd32_memory(unsigned char memory)     { return cd32_mode() ? (unsigned char)((memory & 0x40) | 0x03 | (cd32_exp() ? 0x30 : 0)) : memory; }
unsigned char cd32_autofire(unsigned char autofire) { return cd32_mode() ? (unsigned char)(autofire | 0x04) : autofire; }

void akhal_spi_begin(uint8_t cmd) { EnableOsd(); SPI(cmd); }
uint8_t akhal_spi(uint8_t out) { return SPI(out); }
void akhal_spi_write(const uint8_t *p, int n) { spi_write((const char*)p, (uint16_t)n); }
void akhal_spi_end(void) { DisableOsd(); }

uint64_t akhal_us(void)
{
	static unsigned long last, high;
	unsigned long t = GetTimer(0);
	if (t < last) high++;
	last = t;
	return (((uint64_t)high << 32) | t) * 1000u;
}

int akhal_read_raw(uint32_t lba, uint8_t *buf)
{
	UINT br = 0;
	int track, offset;
	cd_track_t *t;
	FIL *f;
	if (!toc.valid || (int)lba >= toc.end) return -1;
	track = cue_gettrackbylba((int)lba);
	if (track >= toc.last) return -1;
	t = &toc.tracks[track];
	offset = ((int)lba - t->start) * t->sector_size + t->offset;
	f = cue_track_file(track);
	if (!f || offset < 0) {
		memset(buf, 0, AK_SECTOR_BYTES);
		return (t->type == SECTOR_AUDIO) ? 0 : -1;
	}
	DISKLED_ON
	f_lseek(f, offset);
	if (t->sector_size == 2352) {
		f_read(f, buf, 2352, &br);
	} else if (t->sector_size == 2048) {
		f_read(f, buf + 16, 2048, &br);
		ak_mode1_raw(lba, buf + 16, buf);
		br += 2352 - 2048;
	} else {
		memset(buf, 0, 16);
		ak_mode1_raw(lba, buf + 16, buf);
		buf[15] = 0x02;
		f_read(f, buf + 16, 2336, &br);
		br += 16;
	}
	DISKLED_OFF
	return (br == 2352) ? 0 : -1;
}

int akhal_cdda_ready(void)
{
	unsigned char c;
	EnableFpga();
	SPI(CMD_IDE_CDDA_RD);
	SPI(0x00); SPI(0x00); SPI(0x00); SPI(0x00); SPI(0x00); SPI(0x00);
	c = SPI(0x00);
	DisableFpga();
	return c & 0x01;
}

void akhal_cdda_write(const uint8_t *buf)
{
	EnableFpga();
	SPI(CMD_IDE_CDDA_WR);
	SPI(0x00); SPI(0x00); SPI(0x00); SPI(0x00); SPI(0x00);
	spi_write((const char*)buf, 2352);
	DisableFpga();
}

void akhal_cdda_flush(void) { }

#ifdef CD32_LOGFILE
#define CD32_LOG_BYTES 32768
#define CD32_LOG_MAX   (4UL << 20)
extern uint8_t fast_buf[];
#define cd32_log ((char *)fast_buf)
static int  cd32_log_len;
static char cd32_log_open;
static unsigned long cd32_log_total, cd32_log_timer;

static void cd32_log_flush(void)
{
	FIL f;
	UINT bw;
	if (!cd32_log_len) return;
	if (cd32_log_total < CD32_LOG_MAX &&
	    f_open(&f, "/CD32LOG.TXT", FA_WRITE | (cd32_log_open ? FA_OPEN_ALWAYS : FA_CREATE_ALWAYS)) == FR_OK) {
		f_lseek(&f, f_size(&f));
		f_write(&f, cd32_log, cd32_log_len, &bw);
		f_close(&f);
		cd32_log_open = 1;
		cd32_log_total += cd32_log_len;
	}
	cd32_log_len = 0;
}
#endif

void akhal_log(const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	viprintf(fmt, ap);
	va_end(ap);
	iprintf("\n");
#ifdef CD32_LOGFILE
	if (cd32_log_len < CD32_LOG_BYTES - 200) {
		int n = siprintf(cd32_log + cd32_log_len, "%lu ", (unsigned long)GetTimer(0));
		va_start(ap, fmt);
		n += vsniprintf(cd32_log + cd32_log_len + n, 180, fmt, ap);
		va_end(ap);
		cd32_log_len += n;
		cd32_log[cd32_log_len++] = '\n';
	}
	if (cd32_log_len > CD32_LOG_BYTES - 1200) cd32_log_flush();
#endif
}

static void nvram_from_card(void)
{
	FIL f;
	UINT br;
	memset(nvram, 0, AK_NVRAM_BYTES);
	nvram[1] = 0x56; nvram[2] = 0xA9; nvram[8] = 0x02;
	if (f_open(&f, CD32_NVRAM, FA_READ) == FR_OK) {
		f_read(&f, nvram, AK_NVRAM_BYTES, &br);
		f_close(&f);
	}
	ak_nvram_load(nvram);
}

static void nvram_to_card(void)
{
	FIL f;
	UINT bw;
	ak_nvram_read(nvram);
#ifdef CD32_NO_CARD_WRITE
	iprintf("CD32: NVRAM not saved (test build)\n");
	return;
#endif
	if (f_open(&f, CD32_NVRAM, FA_WRITE | FA_CREATE_ALWAYS) == FR_OK) {
		f_write(&f, nvram, AK_NVRAM_BYTES, &bw);
		f_close(&f);
		iprintf("CD32: NVRAM saved\n");
	}
}

static void send_disc(void)
{
	ak_toc_t *t = ak_toc();
	int i = 0;
	memset(t, 0, sizeof *t);
	if (cd32_disc && toc.valid) {
		for (i = 0; i < toc.last && i < AK_MAX_TRACKS; i++) {
			t->track[i].number = (uint8_t)(i + 1);
			t->track[i].data   = (toc.tracks[i].type != SECTOR_AUDIO);
			t->track[i].start  = (uint32_t)toc.tracks[i].start;
			t->track[i].length = (uint32_t)(toc.tracks[i].end - toc.tracks[i].start);
		}
		t->ntracks = i;
		t->leadout = (uint32_t)toc.end;
	}
	ak_disc_changed();
}

static signed char free_image_slot(void)
{
	int i;
	for (i = HARDFILES - 1; i >= 0; i--)
		if (!(config.hardfile[i].present && (config.hardfile[i].enabled & HDF_TYPEMASK) == HDF_FILE)) return (signed char)i;
	return -1;
}

char cd32_mount(const char *name)
{
	char res = CUE_RES_OK;
	const char *p;
	cd32_resync();
	cd32_disc = 0;
	cd32_name[0] = 0;
	toc.valid = 0;
	if (name) {
		cd32_slot = free_image_slot();
		if (cd32_slot < 0) return CUE_RES_BINERR;
#ifdef CUE_MULTI_FILE
		cue_set_aux_image(NULL);
		cue_set_multi_file(1);
#endif
		res = cue_parse(name, &sd_image[cd32_slot]);
		if (!res && toc.valid) {
			cd32_disc = 1;
			p = strrchr(name, '/');
			strncpy(cd32_name, p ? p + 1 : name, sizeof(cd32_name) - 1);
			cd32_name[sizeof(cd32_name) - 1] = 0;
		}
	}
	send_disc();
	return res;
}

void cd32_init(void)
{
	cd32_on = 0;
	cd32_disc = 0;
	cd32_name[0] = 0;
	nvram_pending = 0;
}

void cd32_speed_changed(void)
{
	if (cd32_on) ak_set_enable(1, config.cd32speed & 3);
}

void cd32_apply(void)
{
	char on = cd32_mode();
	if (!cd32_supported()) return;
	if (on && !cd32_on) {
		ak_init();
		ak_set_enable(1, config.cd32speed & 3);
		nvram_from_card();
		send_disc();
	} else {
		ak_set_enable(on, config.cd32speed & 3);
	}
	cd32_on = on;
	nvram_pending = 0;
}

void cd32_resync(void)
{
	if (!cd32_mode()) return;
	if (!cd32_on) { cd32_apply(); return; }
	ak_set_enable(1, config.cd32speed & 3);
	ctrl_timer = GetTimer(1000);
}

void cd32_poll(void)
{
	if (!cd32_on) return;
	if (CheckTimer(ctrl_timer)) cd32_resync();
#ifdef CD32_LOGFILE
	if (CheckTimer(cd32_log_timer)) { cd32_log_flush(); cd32_log_timer = GetTimer(500); }
#endif
	if (cd32_disc && cd32_slot >= 0 && config.hardfile[cd32_slot].present
	    && (config.hardfile[cd32_slot].enabled & HDF_TYPEMASK) == HDF_FILE) cd32_mount(NULL);
	ak_poll();
	if (ak_nvram_dirty()) {
		if (!nvram_pending) {
			nvram_pending = 1;
			nvram_timer = GetTimer(2000);
		} else if (CheckTimer(nvram_timer)) {
			nvram_pending = 0;
			nvram_to_card();
		}
	}
}
