// CD32 drive model for the Minimig core's native Akiko CD controller
#ifndef AKIKO_DRIVE_H
#define AKIKO_DRIVE_H

#include <stdint.h>

#define AK_SECTOR_BYTES  2352
#define AK_SUB_BYTES     96
#define AK_NVRAM_BYTES   1024
#define AK_MAX_TRACKS    99

#define AK_SPI_STATUS    0xC0
#define AK_SPI_CMD_RD    0xC4
#define AK_SPI_RESULT    0xC8
#define AK_SPI_SECTOR    0xCC
#define AK_SPI_SUBCODE   0xD0
#define AK_SPI_NVR_LOAD  0xD4
#define AK_SPI_NVR_RD    0xD8
#define AK_SPI_CONTROL   0xDC

#define AK_ST_CMD        0x01
#define AK_ST_SEC_REQ    0x02
#define AK_ST_RX_BUSY    0x04
#define AK_ST_NVR_DIRTY  0x08
#define AK_ST_RST_SHIFT  4
#define AK_ST_MAGIC_MASK 0xC0
#define AK_ST_MAGIC      0x80

typedef struct {
	uint8_t  number;
	uint8_t  data;
	uint32_t start;
	uint32_t length;
} ak_track_t;

typedef struct {
	int        ntracks;
	ak_track_t track[AK_MAX_TRACKS];
	uint32_t   leadout;
} ak_toc_t;

void     akhal_spi_begin(uint8_t cmd);
uint8_t  akhal_spi(uint8_t out);
void     akhal_spi_write(const uint8_t *p, int n);
void     akhal_spi_end(void);
uint64_t akhal_us(void);
int      akhal_read_raw(uint32_t lba, uint8_t *buf2352);
int      akhal_cdda_ready(void);
void     akhal_cdda_write(const uint8_t *buf2352);
void     akhal_cdda_flush(void);
void     akhal_log(const char *fmt, ...);

void ak_init(void);
void ak_set_enable(int on, int speed);
ak_toc_t *ak_toc(void);
void ak_disc_changed(void);
void ak_poll(void);
int  ak_nvram_dirty(void);
void ak_nvram_read(uint8_t *buf1024);
void ak_nvram_load(const uint8_t *buf1024);
void ak_mode1_raw(uint32_t lba, const uint8_t *data2048, uint8_t *buf2352);

#endif
