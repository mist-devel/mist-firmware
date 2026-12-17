#ifndef CD32_H
#define CD32_H

#define CD32_KICKSTART "KICKCD32.ROM"
#define CD32_NVRAM     "/CD32.NVR"

#define CD32_SPEED_DEFAULT 0

#ifdef HAVE_CD32
char cd32_supported(void);
char cd32_mode(void);
char cd32_only(void);
char cd32_turbo_ok(void);
char cd32_tf328_ok(void);
char cd32_tf330_ok(void);
unsigned char cd32_exp(void);

unsigned char cd32_cpu(unsigned char cpu);
unsigned char cd32_chipset(unsigned char chipset);
unsigned char cd32_memory(unsigned char memory);
unsigned char cd32_autofire(unsigned char autofire);

void cd32_init(void);
void cd32_apply(void);
char cd32_mount(const char *name);
char cd32_mounted(void);
const char *cd32_image_name(void);
void cd32_poll(void);
void cd32_resync(void);
void cd32_speed_changed(void);

#else
#define cd32_supported()   0
#define cd32_mode()        0
#define cd32_only()        0
#define cd32_turbo_ok()    0
#define cd32_tf328_ok()    0
#define cd32_tf330_ok()    0
#define cd32_exp()         0
#define cd32_cpu(x)        (x)
#define cd32_chipset(x)    (x)
#define cd32_memory(x)     (x)
#define cd32_autofire(x)   (x)
#define cd32_init()
#define cd32_apply()
#define cd32_mount(x)      0
#define cd32_mounted()     0
#define cd32_image_name()  ""
#define cd32_poll()
#define cd32_resync()
#define cd32_speed_changed()
#endif

#endif
