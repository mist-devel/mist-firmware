#ifndef MENU_MINIMIG_H
#define MENU_MINIMIG_H

// UI strings, used by boot messages
extern const char *config_filter_msg[];
extern const char *config_memory_chip_msg[];
extern const char *config_memory_slow_msg[];
extern const char *config_memory_fast_msg[];
extern const char *config_scanline_msg[];
extern const char *config_hdf_msg[];
extern const char *config_chipset_msg[];
const char *config_memory_fast_txt();

#define MINIMIG_CAP_VALID   0x80
#define MINIMIG_CAP_CPU030  0x01
#define MINIMIG_CAP_FX68K   0x02
#define MINIMIG_CAP_CE020   0x04
#define MINIMIG_CAP_CD32    0x08
#define MINIMIG_CAP_CD32ONLY 0x10
#define MINIMIG_CAP_TF328   0x20
#define MINIMIG_CAP_TF330   0x40
extern unsigned char minimig_ver_caps;
const char *minimig_cpu_txt(unsigned char cpu);
char minimig_cpu_32bit(unsigned char cpu);
char minimig_cpu_noturbo(unsigned char cpu);

void SetupMinimigMenu();

#endif
