/* Anti-brick safety net (punto 3): pure, host-testable gates.
 *
 * Default behaviour is unchanged: nothing here runs unless the user
 * explicitly holds the OSD/Menu button at boot AND a valid
 * /RECOVERY.UPG is present on SD AND confirms with the RESET button.
 *
 * The ATSAMV71N20B on SiDi128 has 1 MiB of internal flash; the
 * AT91SAM7S256 on MiST has 256 KiB.  An upgrade image larger
 * than that must be rejected before any flash write: the stock
 * WriteFirmware loop had no bound and would program past the end of
 * flash.  No alignment requirement is imposed: the stock
 * firmware_261108.upg ROM size is 275104 bytes (275104 % 512 = 160),
 * so requiring a 512 multiple would reject the stock return image.
 */
#ifndef RECOVERY_H
#define RECOVERY_H

#include <stdint.h>
#include <string.h>

#ifdef CONFIG_CHIP_SAMV71
#define FW_FLASH_MAX_SIZE (1024UL * 1024UL) /* ATSAMV71N20B: 1 MiB */
#else
#define FW_FLASH_MAX_SIZE (256UL * 1024UL)  /* AT91SAM7S256: 256 KiB */
#endif

/* ROM image size gate: non-empty and fits the physical flash. */
static inline int fw_rom_size_ok(uint32_t rom_size)
{
    return rom_size > 0 && rom_size <= FW_FLASH_MAX_SIZE;
}

/* Header field gate shared by CheckFirmware (target) and host tests.
 * id must be exactly FW_ID (7 chars) + NUL, base must be 0 (mkupg and
 * the stock image both use 0; WriteFirmware always writes at flash
 * base, so a non-zero base would be silently ignored - reject it),
 * rom_size must fit flash and match the actual file payload size. */
static inline int fw_header_fields_ok(const unsigned char *id,
                                      const char *fw_id,
                                      uint32_t base,
                                      uint32_t rom_size,
                                      uint64_t file_size,
                                      uint32_t header_size)
{
    if (strncmp((const char *)id, fw_id, 7) != 0 || id[7] != 0)
        return 0;
    if (base != 0)
        return 0;
    if (!fw_rom_size_ok(rom_size))
        return 0;
    if (file_size < header_size)
        return 0;
    if ((uint64_t)rom_size != file_size - header_size)
        return 0;
    return 1;
}

typedef enum {
    RECOVERY_SKIP = 0,      /* normal boot, stock behaviour */
    RECOVERY_WAIT_CONFIRM,  /* valid return image: stop before writing */
    RECOVERY_WRITE          /* explicitly confirmed: stock reflash path */
} recovery_action_t;

/* Decision gate.  Writing requires ALL of: button held at boot,
 * recovery file present, full validation passed, explicit confirm.
 * Any missing piece means normal boot (or waiting, never writing). */
static inline recovery_action_t recovery_decide(int button_held,
                                                int file_present,
                                                int check_ok,
                                                int confirmed)
{
    if (!button_held || !file_present || !check_ok)
        return RECOVERY_SKIP;
    if (!confirmed)
        return RECOVERY_WAIT_CONFIRM;
    return RECOVERY_WRITE;
}

#ifdef RECOVERY_TARGET
/* Early-boot check, called from main() after the SD/FAT is mounted
 * (FindDrive) and before heavy init (font/user_io/FPGA).  No-op in
 * the normal case.  recovery.c is only built for SAMV71
 * (Makefile.SAMV71), so other targets get an empty stub: the
 * default AT91SAM7S256 build (CI "make") must still link. */
#ifdef CONFIG_CHIP_SAMV71
void recovery_early_check(void);
#else
static inline void recovery_early_check(void) {}
#endif
#endif

#endif /* RECOVERY_H */
