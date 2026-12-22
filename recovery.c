/* Anti-brick early recovery (punto 3).  See recovery.h.
 *
 * Trigger (explicit, double-gated, default = stock boot):
 *   1. OSD/Menu button (BTN_OSD, MenuButton()) held at power-on.
 *      This input is not read early by stock main() - only
 *      UserButton()/BTN_RESET is, for the USB-boot toggle - so using
 *      it here does not change any stock early-boot behaviour.
 *   2. /RECOVERY.UPG present on SD and passing the strengthened
 *      CheckFirmware (header CRC, FW_ID, size <= 1 MiB flash,
 *      base == 0, ROM CRC32).
 * Then the firmware STOPS before writing: DISKLED blinks and it waits
 * up to 30 s for an explicit confirmation (RESET/User button press).
 * Timeout or no confirmation = normal boot, flash untouched.
 * On confirmation it uses the existing stock WriteFirmware path
 * (RAMFUNC, interrupts off, MCUReset at the end) - no new flash code.
 *
 * The watchdog is deliberately NOT enabled here: see the punto 3
 * report.  In short, WriteFirmware runs ~8 s+ with interrupts
 * disabled and no kick exists anywhere in the tree, and a watchdog
 * reset would reboot the same image (no fallback bootloader), so it
 * adds brick/reset-loop risk without recovery value.
 */
#define RECOVERY_TARGET 1
#include "recovery.h"
#include "attrs.h"
#include "hardware.h"
#include "firmware.h"
#include "fat_compat.h"

#define RECOVERY_FILE "/RECOVERY.UPG"
#define RECOVERY_CONFIRM_TIMEOUT_MS 30000UL

void recovery_early_check(void)
{
    FIL file;
    int file_present;
    unsigned long deadline;
    int confirmed = 0;

    if (!MenuButton())
        return; /* normal boot: stock behaviour, zero delay */

    iprintf("Recovery: Menu button held at boot\r");

    file_present = (f_open(&file, RECOVERY_FILE, FA_READ) == FR_OK);
    if (file_present)
        f_close(&file);

    if (recovery_decide(1, file_present, 1, 0) != RECOVERY_WAIT_CONFIRM) {
        iprintf("Recovery: %s not found, normal boot\r", RECOVERY_FILE);
        return;
    }

    if (!CheckFirmware(RECOVERY_FILE)) {
        iprintf("Recovery: %s invalid, normal boot\r", RECOVERY_FILE);
        return;
    }

    /* Valid return image.  Stop before writing, await confirmation. */
    iprintf("Recovery: valid %s, press RESET within 30s to reflash\r",
            RECOVERY_FILE);
    deadline = GetTimer(RECOVERY_CONFIRM_TIMEOUT_MS);
    while (!CheckTimer(deadline)) {
        DISKLED_ON;
        WaitTimer(125);
        DISKLED_OFF;
        WaitTimer(125);
        if (UserButton()) {
            confirmed = 1;
            break;
        }
    }

    if (recovery_decide(1, 1, 1, confirmed) != RECOVERY_WRITE) {
        iprintf("Recovery: not confirmed, normal boot\r");
        return;
    }

    iprintf("Recovery: confirmed, reflashing stock return image\r");
    DISKLED_ON;
    WriteFirmware(RECOVERY_FILE); /* stock path; resets on success */
    /* WriteFirmware only returns if it refused before touching flash
     * (open/seek/size gate): fall through to normal boot. */
    iprintf("Recovery: WriteFirmware refused, normal boot\r");
    DISKLED_OFF;
}
