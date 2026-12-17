// CD32 drive model for the Minimig core's native Akiko CD controller
#include <string.h>
#include <stdlib.h>
#include "akiko_drive.h"

#define CH_ERR_BADCOMMAND  0x80
#define CH_ERR_NODISK      0xf8
#define CH_ERR_CHECKSUM    0x88
#define CDS_ERROR          0x80
#define CDS_PLAYING        0x08
#define CDS_PLAYEND        0x00

#define AK_FIRMWARE        "CHINON  O-658-2 24"
#define AK_CMD_MAX         32

static const int command_lengths[16] = { 1, 2, 1, 1, 12, 2, 1, 1, 4, 1, 2, -1, -1, -1, -1, -1 };

static ak_toc_t toc;
static uint8_t  ak_enabled, ak_speed;

static uint8_t  cd_initialized, cd_paused, cd_playing, cd_led_state, cd_door = 1;
static uint32_t cd_play_start_lba, cd_play_end_lba;
static int32_t  cd_data_lba_base = -1, cd_data_lba_end = -1, cd_data_lba_last = -1, cd_head_lba = -1;
static uint64_t cd_seek_ready_us;
static uint16_t cd_sec_cnt_last;
static uint32_t cd_sec_cnt_high;
static int      cd_rst_seen = -1;
static int      cdrom_speed = 1;

static int8_t   cd_audio_timeout;
static uint64_t cd_audio_notify_us;
#define AK_PLAY_NOTIFY_US 640

static int32_t  cd_cdda_q_pos = -1, cd_cdda_q_end = -1, cd_cdda_lba_next = -1, cd_cdda_lba_end = -1;

static int8_t   cd_media_level = -1;
static uint8_t  cd_media_push_pending, cd_media_event, cd_media_swap_absent;
static uint64_t cd_media_swap_ready_us;
#define AK_SWAP_SETTLE_US 700000

#define AK_TOC_REPEAT          3
#define AK_TOC_PUSH_PERIOD_US  1667
#define AK_TOC_MAX_POINTS      102
#define AK_CMD_TURNAROUND_US   1000
static uint8_t  toc_point_count;
static int16_t  toc_push_idx = -1;
static uint64_t toc_push_last_us;
static uint8_t  toc_dump_tail;
static uint64_t cmd_hold_until_us;

#ifndef AK_DRIVE_MECHANICS
#define AK_DRIVE_MECHANICS 0
#endif
#define AK_SPIN_UP_COLD_US 8800000
#define AK_SPIN_UP_WARM_US 3500000
static uint32_t cd_spin_owed_us;
static uint64_t cd_spin_ready_us;

static uint8_t  nvr_dirty_seen;
#ifdef CD32_SHARED_BUFFERS
extern unsigned char sector_buffer[];
#define secbuf sector_buffer
#else
static uint8_t  secbuf[AK_SECTOR_BYTES];
#endif

static uint8_t bcd_to_bin(uint8_t b) { return (uint8_t)(((b >> 4) * 10u) + (b & 0x0fu)); }
static uint8_t bin_to_bcd(uint8_t v) { return (uint8_t)(((v / 10u) << 4) | (v % 10u)); }
static uint32_t msf_to_lba(uint8_t m, uint8_t s, uint8_t f) { return (((uint32_t)m * 60u + s) * 75u + f) - 150u; }

static int cd_media_present(void) { return cd_media_level == 1; }

static uint8_t ak_status(uint16_t *counter)
{
	uint8_t f, h, l;
	akhal_spi_begin(AK_SPI_STATUS);
	f = akhal_spi(0); h = akhal_spi(0); l = akhal_spi(0);
	akhal_spi_end();
	if (counter) *counter = (uint16_t)((h << 8) | l);
	return f;
}

static void ak_wait_status_bit(uint8_t mask, int want_set, int max_iters)
{
	int i;
	for (i = 0; i < max_iters; i++) {
		uint8_t s = ak_status(0);
		if (((s & mask) != 0) == (want_set != 0)) return;
	}
}

static int ak_drain_command(uint8_t *buf)
{
	int op, payload_len, total, i;
	akhal_spi_begin(AK_SPI_CMD_RD);
	buf[0] = akhal_spi(0);
	op = buf[0] & 0x0f;
	payload_len = command_lengths[op];
	total = (payload_len < 0) ? AK_CMD_MAX : payload_len + 1;
	for (i = 1; i < total; i++) buf[i] = akhal_spi(0);
	akhal_spi_end();
	ak_wait_status_bit(AK_ST_CMD, 0, 200);
	return total;
}

static void ak_send_response(const uint8_t *payload, int len)
{
	uint8_t out[AK_CMD_MAX + 1];
	uint32_t sum = 0;
	int i;
	if (len < 1 || len > AK_CMD_MAX) return;
	memcpy(out, payload, (size_t)len);
	for (i = 0; i < len; i++) sum += out[i];
#ifdef CD32_LOGFILE
	akhal_log("akiko: res %d %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x %02x", len,
		out[0], len > 1 ? out[1] : 0, len > 2 ? out[2] : 0, len > 3 ? out[3] : 0, len > 4 ? out[4] : 0, len > 5 ? out[5] : 0,
		len > 6 ? out[6] : 0, len > 7 ? out[7] : 0, len > 8 ? out[8] : 0, len > 9 ? out[9] : 0, len > 10 ? out[10] : 0,
		len > 11 ? out[11] : 0, len > 12 ? out[12] : 0, len > 13 ? out[13] : 0, len > 14 ? out[14] : 0, len > 15 ? out[15] : 0);
#endif
	out[len] = (uint8_t)(0xff - (sum & 0xff));
	akhal_spi_begin(AK_SPI_RESULT);
	akhal_spi_write(out, len + 1);
	akhal_spi_end();
	ak_wait_status_bit(AK_ST_RX_BUSY, 1, 200);
}

static void ak_push_sector(const uint8_t *buf)
{
	akhal_spi_begin(AK_SPI_SECTOR);
	akhal_spi_write(buf, AK_SECTOR_BYTES);
	akhal_spi_end();
}

static void ak_push_subcode(const uint8_t *d96)
{
	akhal_spi_begin(AK_SPI_SUBCODE);
	akhal_spi_write(d96, AK_SUB_BYTES);
	akhal_spi_end();
}

static void ak_control(int clear_dirty)
{
	akhal_spi_begin(AK_SPI_CONTROL);
	akhal_spi((uint8_t)((clear_dirty ? 0x80 : 0) | ((ak_speed & 3) << 1) | (ak_enabled ? 1 : 0)));
	akhal_spi_end();
}

int ak_nvram_dirty(void) { return nvr_dirty_seen; }

void ak_nvram_read(uint8_t *buf)
{
	int i;
	ak_control(1);
	nvr_dirty_seen = 0;
	for (i = 0; i < AK_NVRAM_BYTES; i++) {
		akhal_spi_begin(AK_SPI_NVR_RD);
		akhal_spi((uint8_t)(i >> 8)); akhal_spi((uint8_t)i);
		akhal_spi(0); akhal_spi(0);
		buf[i] = akhal_spi(0);
		akhal_spi_end();
	}
}

void ak_nvram_load(const uint8_t *buf)
{
	akhal_spi_begin(AK_SPI_NVR_LOAD);
	akhal_spi(0); akhal_spi(0);
	akhal_spi_write(buf, AK_NVRAM_BYTES);
	akhal_spi_end();
}

static uint32_t track_end(int i) { return (i + 1 < toc.ntracks) ? toc.track[i + 1].start : toc.leadout; }

static int cd_sector_is_audio(uint32_t lba)
{
	int i;
	if (!toc.ntracks) return 0;
	if (lba < toc.track[0].start) return !toc.track[0].data;
	for (i = 0; i < toc.ntracks; i++) {
		int gap;
		if (lba < toc.track[i].start || lba >= track_end(i)) continue;
		gap = (i + 1 < toc.ntracks) && lba >= toc.track[i].start + toc.track[i].length;
		return !toc.track[gap ? i + 1 : i].data;
	}
	return 0;
}

static int cd_sector_is_data(uint32_t lba)
{
	int i;
	for (i = 0; i < toc.ntracks; i++) {
		if (!toc.track[i].data) continue;
		if (lba >= toc.track[i].start && lba < track_end(i)) return 1;
	}
	return 0;
}

static void ak_q_position(uint32_t lba, uint8_t q[12])
{
	int i, k, b;
	const ak_track_t *t;
	uint8_t index = 1;
	uint32_t rel, ab;
	uint16_t crc = 0;
	memset(q, 0, 12);
	if (!toc.ntracks) return;
	i = toc.ntracks - 1;
	while (i >= 0 && lba < toc.track[i].start) i--;
	if (i < 0) {
		t = &toc.track[0]; index = 0; rel = t->start - lba;
	} else if (i + 1 < toc.ntracks && lba >= toc.track[i].start + toc.track[i].length) {
		t = &toc.track[i + 1]; index = 0; rel = t->start - lba;
	} else {
		t = &toc.track[i]; rel = lba - t->start;
	}
	ab = lba + 150u;
	q[0] = (uint8_t)((t->data ? 0x40 : 0x00) | 0x01);
	q[1] = bin_to_bcd(t->number);
	q[2] = bin_to_bcd(index);
	q[3] = bin_to_bcd((uint8_t)((rel / 75u) / 60u));
	q[4] = bin_to_bcd((uint8_t)((rel / 75u) % 60u));
	q[5] = bin_to_bcd((uint8_t)(rel % 75u));
	q[7] = bin_to_bcd((uint8_t)((ab / 75u) / 60u));
	q[8] = bin_to_bcd((uint8_t)((ab / 75u) % 60u));
	q[9] = bin_to_bcd((uint8_t)(ab % 75u));
	for (k = 0; k < 10; k++) {
		crc ^= (uint16_t)(q[k] << 8);
		for (b = 0; b < 8; b++) crc = (crc & 0x8000) ? (uint16_t)((crc << 1) ^ 0x1021) : (uint16_t)(crc << 1);
	}
	crc = (uint16_t)~crc;
	q[10] = (uint8_t)(crc >> 8);
	q[11] = (uint8_t)crc;
}

static void ak_subcode_for(uint32_t lba)
{
	uint8_t s[AK_SUB_BYTES], d[AK_SUB_BYTES];
	int i, j;
	memset(s, 0, sizeof s);
	ak_q_position(lba, s + 12);
	for (i = 0; i < AK_SUB_BYTES; i++) {
		int dmask = 0x80, smask = 1 << (7 - (i & 7));
		d[i] = 0;
		for (j = 0; j < 8; j++) {
			if (s[(i / 8) + j * 12] & smask) d[i] |= (uint8_t)dmask;
			dmask >>= 1;
		}
	}
	ak_push_subcode(d);
}

static void toc_entry(int idx, uint8_t *d)
{
	uint8_t control = toc.track[0].data ? 0x04 : 0x00;
	int point;
	uint32_t v;
	memset(d, 0, 13);
	if (idx == 0)      { point = 0xA0; v = toc.track[0].number; }
	else if (idx == 1) { point = 0xA1; v = toc.track[toc.ntracks - 1].number; }
	else if (idx == 2) { point = 0xA2; v = toc.leadout; }
	else {
		const ak_track_t *t = &toc.track[idx - 3];
		point = t->number; v = t->start; control = t->data ? 0x04 : 0x00;
	}
	d[1] = (uint8_t)(1u | (control << 4));
	d[3] = (point < 100) ? bin_to_bcd((uint8_t)point) : (uint8_t)point;
	if (point == 0xA0 || point == 0xA1) {
		d[8] = bin_to_bcd((uint8_t)v);
	} else {
		uint32_t lsn = v + 150u;
		d[8]  = bin_to_bcd((uint8_t)((lsn / 75u) / 60u));
		d[9]  = bin_to_bcd((uint8_t)((lsn / 75u) % 60u));
		d[10] = bin_to_bcd((uint8_t)(lsn % 75u));
	}
}

static void ak_build_toc(void)
{
	toc_point_count = (toc.ntracks < 1) ? 0 : (uint8_t)(toc.ntracks + 3);
	toc_push_idx    = -1;
	toc_dump_tail   = 0;
	toc_push_last_us = 0;
	if (toc_point_count) akhal_log("akiko: TOC %d points, lead-out %lu", (int)toc_point_count, (unsigned long)toc.leadout);
}

static void ak_push_toc_entry(void)
{
	uint8_t r[15];
	int point_idx, tracks, idx, counter;
	memset(r, 0, sizeof r);
	r[0] = 0x06;
	if (!toc_point_count) {
		r[1] = CDS_ERROR | cd_door;
		ak_send_response(r, 15);
		toc_push_idx  = -1;
		toc_dump_tail = 1;
		return;
	}
	point_idx = toc_push_idx / AK_TOC_REPEAT;
	tracks = toc_point_count - 3;
	idx = (point_idx < tracks) ? point_idx + 3 : point_idx - tracks;
	r[1] = 0x0a;
	toc_entry(idx, r + 2);
	counter = toc_push_idx;
	r[6] = bin_to_bcd(99);
	r[7] = bin_to_bcd((uint8_t)(24u + (uint32_t)counter / 75u));
	r[8] = bin_to_bcd((uint8_t)((uint32_t)counter % 75u));
	ak_send_response(r, 15);
	toc_push_idx++;
	if (toc_push_idx / AK_TOC_REPEAT >= toc_point_count) {
		toc_push_idx  = -1;
		toc_dump_tail = 1;
		akhal_log("akiko: TOC delivered");
	}
}

static void stop_cdda(void)
{
	cd_cdda_lba_next = -1;
	cd_cdda_lba_end  = -1;
}

static void cmd_info(const uint8_t *cmd)
{
	uint8_t r[20];
	r[0] = cmd[0];
	r[1] = cd_door;
	memcpy(&r[2], AK_FIRMWARE, 18);
	ak_send_response(r, 20);
	cd_initialized = 2;
}

static void emit_playend_notify(int status)
{
	uint8_t r[2];
	r[0] = 0x04;
	if (status < 0)       r[1] = CDS_ERROR;
	else if (status == 0) r[1] = CDS_PLAYING | 0x02;
	else                  r[1] = CDS_PLAYEND;
	r[1] |= cd_door;
	ak_send_response(r, 2);
}

static void cmd_stop(const uint8_t *cmd)
{
	uint8_t r[2];
	r[0] = cmd[0];
	r[1] = cd_media_present() ? 0x00 : (CH_ERR_NODISK | cd_door);
	if (cd_media_present()) akhal_cdda_flush();
	cd_playing = 0;
	cd_paused = 0;
	cd_data_lba_base = -1;
	cd_data_lba_end  = -1;
	stop_cdda();
	cd_audio_timeout = 0;
	ak_send_response(r, 2);
}

static void cmd_pause(const uint8_t *cmd)
{
	uint8_t r[2];
	r[0] = cmd[0];
	if (!cd_media_present()) {
		r[1] = CH_ERR_NODISK | cd_door;
	} else {
		r[1] = (uint8_t)((cd_playing ? CDS_PLAYING : 0) | cd_door);
		cd_paused = 1;
	}
	toc_push_idx     = -1;
	toc_push_last_us = 0;
	toc_dump_tail    = 0;
	cd_audio_timeout = 0;
	ak_send_response(r, 2);
}

static void cmd_unpause(const uint8_t *cmd)
{
	uint8_t r[2];
	r[0] = cmd[0];
	if (!cd_media_present()) {
		r[1] = CH_ERR_NODISK | cd_door;
	} else {
		r[1] = (uint8_t)((cd_playing ? CDS_PLAYING : 0) | cd_door);
		cd_paused = 0;
	}
	ak_send_response(r, 2);
}

#if AK_DRIVE_MECHANICS
#define AK_FAST_SEEK_DIV 16

static uint32_t cd_drive_seek_ms(int32_t seek)
{
	static const int32_t d[] = { 0, 1000, 10000, 100000, 200000 }, f[] = { 19, 26, 44, 77, 102 };
	int i = 1;
	while (i < 4 && seek > d[i]) i++;
	return (uint32_t)(((seek > d[4]) ? f[4] : f[i - 1] + (f[i] - f[i - 1]) * (seek - d[i - 1]) / (d[i] - d[i - 1])) * 1000 / 75);
}

static uint32_t cd_seek_ms(int32_t lba, int speed)
{
	int32_t head_seek = abs(cd_head_lba - lba);
	uint32_t ms = 0;
	if (!speed) {
		if (head_seek <= 2) return (uint32_t)(1000 / (75 * cdrom_speed));
		return cd_drive_seek_ms(head_seek);
	}
	if (speed < 3) {
		int32_t seek = abs(cd_data_lba_last - lba);
		ms = (uint32_t)(((seek < 100) ? 1 : (seek / 1000 + 10 > 100) ? 100 : seek / 1000 + 10) * 1000 / ((75 * cdrom_speed) << speed));
	}
	if (head_seek > 2) {
		uint32_t floor_ms = cd_drive_seek_ms(head_seek) / AK_FAST_SEEK_DIV;
		if (floor_ms > ms) ms = floor_ms;
	}
	return ms;
}
#else
#define cd_seek_ms(lba, speed) 0u
#endif

static void cmd_multi(const uint8_t *cmd)
{
	uint8_t r[2];
	uint32_t s_msf_total, s_lba, e_lba;
	int seek_negative, data_read;
	int32_t e_pos;
	r[0] = cmd[0];

	if (cd_playing) {
		cd_playing = 0;
		stop_cdda();
		akhal_cdda_flush();
	}
	cd_paused = 0;
	cdrom_speed = (cmd[8] & 0x40) ? 2 : 1;

	if (!cd_media_present()) {
		r[1] = 0x01;
		ak_send_response(r, 2);
		return;
	}

	s_msf_total = (((uint32_t)bcd_to_bin(cmd[1]) * 60u + bcd_to_bin(cmd[2])) * 75u + bcd_to_bin(cmd[3]));
	seek_negative = (s_msf_total < 150u);
	s_lba = s_msf_total - 150u;
	e_lba = msf_to_lba(bcd_to_bin(cmd[4]), bcd_to_bin(cmd[5]), bcd_to_bin(cmd[6]));
	e_pos = (int32_t)e_lba;

	cd_play_start_lba = s_lba;
	cd_play_end_lba   = e_lba;

	data_read = (cmd[7] & 0x80) != 0;
	if (data_read || seek_negative) {
		cd_playing = 0;
		stop_cdda();
		cd_audio_timeout = 0;
	}
	if (data_read) {
		cd_data_lba_base = seek_negative ? -1 : (int32_t)s_lba;
		cd_data_lba_end  = e_pos;
		cd_sec_cnt_last  = 0;
		cd_sec_cnt_high  = 0;
		r[1] = 0x02;
		cd_seek_ready_us = akhal_us() + (uint64_t)cd_seek_ms((int32_t)s_lba, ak_speed) * 1000u;
	} else if (seek_negative) {
		cd_data_lba_base = -1;
		toc_push_idx     = 0;
		toc_push_last_us = 0;
		toc_dump_tail    = 0;
		r[1] = 0x00;
	} else {
		cd_data_lba_base = -1;
		toc_push_idx     = -1;
		toc_dump_tail    = 0;
		r[1] = 0x42;
		if (cd_sector_is_audio(s_lba)) {
			cd_playing       = 1;
			cd_cdda_lba_next = (int32_t)s_lba;
			cd_cdda_lba_end  = e_pos;
			cd_cdda_q_pos    = (int32_t)s_lba;
			cd_cdda_q_end    = e_pos;
			cd_head_lba      = (int32_t)s_lba;
			if (e_pos <= (int32_t)s_lba) {
				stop_cdda();
				cd_audio_timeout = -1;
			} else {
				cd_audio_timeout   = 1;
				cd_audio_notify_us = akhal_us() + AK_PLAY_NOTIFY_US;
			}
		} else {
			stop_cdda();
			cd_audio_timeout = -3;
		}
	}
	ak_send_response(r, 2);
	akhal_log("akiko: %s start %ld end %ld", data_read ? "read" : seek_negative ? "toc" : "play", (long)(int32_t)s_lba, (long)e_pos);
}

static void cmd_led(const uint8_t *cmd)
{
	uint8_t r[2];
	r[0] = cmd[0];
	if (cmd[1] & 0x80) {
		cd_led_state = cmd[1] & 0x01;
		r[1] = cd_led_state;
		ak_send_response(r, 2);
	}
}

static void cmd_subq(const uint8_t *cmd)
{
	uint8_t r[15];
	memset(r, 0, sizeof r);
	r[0] = cmd[0];
	if (toc.ntracks && cd_playing) {
		int32_t pos = (cd_cdda_lba_next >= 0) ? cd_cdda_lba_next : (cd_cdda_q_pos >= 0) ? cd_cdda_q_pos : (int32_t)cd_play_start_lba;
		uint8_t q[12];
		ak_q_position((uint32_t)pos, q);
		r[3] = q[0];
		r[4] = q[1];
		r[5] = q[2];
		memcpy(&r[6], &q[3], 3);
		memcpy(&r[10], &q[7], 3);
	}
	ak_send_response(r, 15);
}

static void cmd_bad(const uint8_t *cmd, uint8_t err_code)
{
	uint8_t r[2];
	r[0] = (uint8_t)((cmd[0] & 0xf0) | 5);
	r[1] = err_code | cd_door;
	ak_send_response(r, 2);
}

static int ak_cdda_pump(void)
{
	uint32_t lba;
	if (cd_cdda_lba_next < 0) return 0;
	if (cd_paused) return 0;
	if (!toc.ntracks) {
		stop_cdda();
		cd_audio_timeout = -3;
		return 0;
	}
	if (!akhal_cdda_ready()) return 0;
	lba = (uint32_t)cd_cdda_lba_next;
	if (lba >= toc.leadout) {
		cd_cdda_q_pos = (int32_t)lba;
		stop_cdda();
		cd_audio_timeout = -1;
		return 0;
	}
	if (!cd_sector_is_audio(lba) || akhal_read_raw(lba, secbuf) != 0) memset(secbuf, 0, AK_SECTOR_BYTES);
	akhal_cdda_write(secbuf);
	cd_cdda_lba_next++;
	cd_cdda_q_pos = cd_head_lba = (int32_t)lba;
	ak_subcode_for(lba);
	if (cd_cdda_lba_next >= cd_cdda_lba_end) {
		cd_cdda_q_pos = cd_cdda_q_end;
		stop_cdda();
		cd_audio_timeout = -1;
	}
	return 1;
}

static uint32_t ak_sector_count(uint16_t counter)
{
	if (counter < cd_sec_cnt_last)
		cd_sec_cnt_high = (cd_sec_cnt_last == 0xffff && !counter) ? cd_sec_cnt_high + 0x10000 : 0;
	cd_sec_cnt_last = counter;
	return cd_sec_cnt_high + counter;
}

static int ak_handle_sec_req(uint16_t counter)
{
	int32_t signed_lba, read_lba;
	int at_end;
	uint16_t c2;
	uint32_t lba;
	if (cd_data_lba_base == -1 || !toc.ntracks) return 0;
	signed_lba = cd_data_lba_base + (int32_t)ak_sector_count(counter);
	if (cd_data_lba_end >= 0 && signed_lba > cd_data_lba_end) {
		cd_data_lba_base = -1;
		cd_data_lba_end  = -1;
		return 0;
	}
	at_end = (cd_data_lba_end >= 0 && signed_lba == cd_data_lba_end);
	read_lba = at_end ? signed_lba - 1 : signed_lba;
	if (read_lba < 0 || !cd_sector_is_data((uint32_t)read_lba)) {
		if (at_end) {
			cd_data_lba_base = -1;
			cd_data_lba_end  = -1;
		}
		return 0;
	}
	lba = (uint32_t)read_lba;
	if (akhal_us() < cd_seek_ready_us) return 0;
	if (akhal_read_raw(lba, secbuf) != 0) return 0;
	ak_status(&c2);
	if (c2 != counter) return 0;
	cd_data_lba_last = cd_head_lba = (int32_t)lba;
	ak_push_sector(secbuf);
	ak_subcode_for(lba);
	if (at_end) {
		cd_data_lba_base = -1;
		cd_data_lba_end  = -1;
	}
	return 1;
}

static void ak_guest_reset(void)
{
	cd_initialized   = 0;
	cd_paused        = 0;
	cd_playing       = 0;
	cd_led_state     = 0;
	cd_data_lba_base = -1;
	cd_data_lba_end  = -1;
	cd_audio_timeout = 0;
	stop_cdda();
	cd_media_push_pending  = 0;
	cd_media_swap_absent   = 0;
	cd_media_swap_ready_us = 0;
	toc_push_idx      = -1;
	toc_dump_tail     = 0;
	cmd_hold_until_us = 0;
	cdrom_speed       = 1;
	cd_sec_cnt_last   = 0;
	cd_sec_cnt_high   = 0;
	akhal_cdda_flush();
	akhal_log("akiko: Amiga reset, drive state cleared");
}

void ak_init(void)
{
	ak_enabled = 0;
	cd_door = 1;
	cd_play_start_lba = cd_play_end_lba = 0;
	cd_data_lba_last = -1;
	cd_head_lba = -1;
	cd_seek_ready_us = 0;
	cd_rst_seen = -1;
	cd_media_level = -1;
	cd_media_event = 0;
	toc_point_count = 0;
	toc_push_last_us = 0;
	cd_spin_owed_us = 0;
	cd_spin_ready_us = 0;
	nvr_dirty_seen = 0;
	ak_guest_reset();
}

void ak_set_enable(int on, int speed)
{
	ak_enabled = on ? 1 : 0;
	ak_speed = (uint8_t)(speed & 3);
	ak_control(0);
}

ak_toc_t *ak_toc(void) { return &toc; }

void ak_disc_changed(void)
{
	cd_media_event = 1;
	cd_spin_owed_us  = (!AK_DRIVE_MECHANICS || !toc.ntracks) ? 0 : (cd_initialized < 2) ? AK_SPIN_UP_COLD_US : AK_SPIN_UP_WARM_US;
	cd_spin_ready_us = 0;
}

static void ak_spin_up(uint64_t now_us)
{
	if (!cd_spin_owed_us) return;
	cd_spin_ready_us = now_us + cd_spin_owed_us;
	cd_spin_owed_us  = 0;
}

void ak_poll(void)
{
	const int mounted = ak_enabled && toc.ntracks > 0;
	const int8_t level = mounted ? 1 : 0;
	uint8_t status, cmd[AK_CMD_MAX];
	uint16_t counter;
	int rst, rx_idle, n, op, expected_len;
	uint64_t now_us;

	if (level != cd_media_level || cd_media_event) {
		const int swap = cd_media_event && (level == 1) && (cd_initialized >= 1);
		cd_media_event   = 0;
		cd_data_lba_base = -1;
		cd_data_lba_end  = -1;
		cd_head_lba      = -1;
		stop_cdda();
		cd_playing       = 0;
		cd_paused        = 0;
		cd_audio_timeout = 0;
		toc_point_count  = 0;
		toc_push_idx     = -1;
		toc_dump_tail    = 0;
		if (ak_enabled) akhal_cdda_flush();
		cd_media_level   = level;
		cd_media_push_pending = 1;
		if (swap) cd_media_swap_absent = 1;
		if (level == 1) ak_build_toc();
		if (level == 1 && !swap) ak_spin_up(akhal_us());
		akhal_log("akiko: disc %s", level ? "present" : "absent");
	}
	if (!ak_enabled) return;

	status = ak_status(&counter);
	if ((status & AK_ST_MAGIC_MASK) != AK_ST_MAGIC) return;

	rst = (status >> AK_ST_RST_SHIFT) & 3;
	if (rst != cd_rst_seen) {
		if (cd_rst_seen >= 0) ak_guest_reset();
		cd_rst_seen = rst;
		return;
	}
	if (status & AK_ST_NVR_DIRTY) nvr_dirty_seen = 1;

	rx_idle = !(status & AK_ST_RX_BUSY);
	now_us = akhal_us();

	if (toc_dump_tail && rx_idle) {
		toc_dump_tail = 0;
		cmd_hold_until_us = now_us + AK_CMD_TURNAROUND_US;
	}

	if (cd_initialized == 0 && rx_idle) {
		if (cd_media_present()) {
			uint8_t r[2];
			r[0] = 0x0a;
			r[1] = 0x83;
			ak_send_response(r, 2);
		}
		cd_media_push_pending = 0;
		cd_initialized = 1;
		return;
	}

	if (cd_media_swap_absent && cd_initialized >= 1 && rx_idle) {
		uint8_t r[2];
		r[0] = 0x0a;
		r[1] = 0x00;
		ak_send_response(r, 2);
		cd_media_swap_absent   = 0;
		cd_media_swap_ready_us = now_us + AK_SWAP_SETTLE_US;
		return;
	}

	if (cd_media_push_pending && cd_initialized >= 1 && rx_idle
	    && (!cd_media_swap_ready_us || now_us >= cd_media_swap_ready_us)) {
		uint8_t r[2];
		cd_media_swap_ready_us = 0;
		r[0] = 0x0a;
		r[1] = cd_media_present() ? 0x83 : 0x00;
		ak_send_response(r, 2);
		cd_media_push_pending = 0;
		ak_build_toc();
		if (cd_media_present()) ak_spin_up(now_us);
		return;
	}

	if (cd_audio_timeout != 0 && rx_idle && cd_initialized >= 2) {
		if (cd_audio_timeout == 1) {
			if (now_us >= cd_audio_notify_us) {
				emit_playend_notify(0);
				cd_audio_timeout = 0;
				return;
			}
		} else if (cd_audio_timeout == -1) {
			cd_audio_timeout = -2;
		} else if (cd_audio_timeout == -2) {
			emit_playend_notify(1);
			cd_playing = 0;
			cd_audio_timeout = 0;
			return;
		} else if (cd_audio_timeout == -3) {
			emit_playend_notify(-1);
			cd_playing = 0;
			cd_audio_timeout = 0;
			return;
		}
	}

	if (cd_initialized == 2 && toc_push_idx >= 0 && rx_idle
	    && !(now_us < cd_spin_ready_us && !ak_speed)
	    && (now_us - toc_push_last_us) >= AK_TOC_PUSH_PERIOD_US) {
		toc_push_last_us = now_us;
		ak_push_toc_entry();
		return;
	}

	if (ak_cdda_pump()) return;

	if (status & AK_ST_SEC_REQ) {
		if (ak_handle_sec_req(counter)) return;
	}

	if (!(status & AK_ST_CMD)) return;
	if (toc_push_idx >= 0 || toc_dump_tail || now_us < cmd_hold_until_us) return;

	n = ak_drain_command(cmd);
	op = cmd[0] & 0x0f;
	expected_len = command_lengths[op];
	if (expected_len > 0) {
		int chk_total = expected_len + 1, i;
		uint32_t sum = 0;
		if (n < chk_total) { cmd_bad(cmd, CH_ERR_CHECKSUM); return; }
		for (i = 0; i < chk_total; i++) sum += cmd[i];
		if ((sum & 0xff) != 0xff) { cmd_bad(cmd, CH_ERR_CHECKSUM); return; }
	}
#ifdef CD32_LOGFILE
	akhal_log(
#else
	if (op != 0x05) akhal_log(
#endif
"akiko: cmd %02x %02x %02x %02x %02x %02x %02x %02x %02x", cmd[0], cmd[1], cmd[2], cmd[3], cmd[4], cmd[5], cmd[6], cmd[7], cmd[8]);

	switch (op) {
		case 0x00: { uint8_t r[1]; r[0] = cmd[0]; ak_send_response(r, 1); break; }
		case 0x01: cmd_stop(cmd);    break;
		case 0x02: cmd_pause(cmd);   break;
		case 0x03: cmd_unpause(cmd); break;
		case 0x04: cmd_multi(cmd);   break;
		case 0x05: cmd_led(cmd);     break;
		case 0x06: cmd_subq(cmd);    break;
		case 0x07: cmd_info(cmd);    break;
		case 0x08:
		case 0x09:
		case 0x0a: break;
		default:   cmd_bad(cmd, CH_ERR_BADCOMMAND); break;
	}
}

static uint8_t gf2(uint8_t a) { return (uint8_t)((a << 1) ^ ((a & 0x80) ? 0x1D : 0)); }

static uint8_t gf_div3(uint8_t v)
{
	uint8_t r = 0, m = 0xF4;
	while (v) {
		if (v & 1) r ^= m;
		m = gf2(m);
		v >>= 1;
	}
	return r;
}

static void ecc_block(const uint8_t *src, uint32_t major_count, uint32_t minor_count, uint32_t major_mult, uint32_t minor_inc, uint8_t *dest)
{
	uint32_t size = major_count * minor_count, major, minor;
	for (major = 0; major < major_count; major++) {
		uint32_t index = (major >> 1) * major_mult + (major & 1);
		uint8_t ecc_a = 0, ecc_b = 0;
		for (minor = 0; minor < minor_count; minor++) {
			uint8_t temp = src[index];
			index += minor_inc;
			if (index >= size) index -= size;
			ecc_a ^= temp;
			ecc_b ^= temp;
			ecc_a = gf2(ecc_a);
		}
		ecc_a = gf_div3((uint8_t)(gf2(ecc_a) ^ ecc_b));
		dest[major] = ecc_a;
		dest[major + major_count] = ecc_a ^ ecc_b;
	}
}

void ak_mode1_raw(uint32_t lba, const uint8_t *data, uint8_t *buf)
{
	uint32_t f = lba + 150u, edc = 0, i;
	int k;
	buf[0] = 0x00;
	memset(buf + 1, 0xff, 10);
	buf[11] = 0x00;
	buf[12] = bin_to_bcd((uint8_t)(f / (75u * 60u)));
	buf[13] = bin_to_bcd((uint8_t)((f / 75u) % 60u));
	buf[14] = bin_to_bcd((uint8_t)(f % 75u));
	buf[15] = 0x01;
	if (data != buf + 16) memmove(buf + 16, data, 2048);
	for (i = 0; i < 2064; i++) {
		edc ^= buf[i];
		for (k = 0; k < 8; k++) edc = (edc >> 1) ^ ((edc & 1) ? 0xD8018001u : 0);
	}
	buf[2064] = (uint8_t)edc; buf[2065] = (uint8_t)(edc >> 8); buf[2066] = (uint8_t)(edc >> 16); buf[2067] = (uint8_t)(edc >> 24);
	memset(buf + 2068, 0, 8);
	ecc_block(buf + 12, 86, 24, 2, 86, buf + 2076);     // P
	ecc_block(buf + 12, 52, 43, 86, 88, buf + 2248);    // Q
}
