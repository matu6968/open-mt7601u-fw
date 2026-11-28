#include "mt7601u_runtime.h"

/* IMILAB bsp_init (ILM 0x39ac) prints a fixed 0x28 MHz; it reads no clock
 * register. */
#define MT7601U_CPU_CLOCK_MHZ	40u
/* SYS+0x410 hardware timer reload. IMILAB FUN_4a58 prints it as hw_tmr
 * alongside a 1000 Hz, 1 ms tick before making the same write. */
#define MT7601U_HW_TIMER	0x4Eu

#if INDEPENDENT_LOGGING
/* Build and version halfwords of the "Vers" record at the end of
 * .image_footer (station.ld), the same words the image header carries. */
extern const uint32_t __fw_version;
#endif

void mt7601u_boot_init(struct mt7601u_runtime *runtime)
{
	/* IMILAB bsp_init banner, in its order. */
	mt7601u_log_printf("=================(-)==================");
	mt7601u_log_printf("\n\nFirmware on %s %s\n", __DATE__, __TIME__);
	/* IMILAB prints its release ID word here (ILM 0xca80, 0x02097641),
	 * the value its FUN_SET selector 7 returns to the host. This image's
	 * host-visible identity is the COM_REG1 word. */
	mt7601u_log_printf("\nWIFI Firmware Version 0x%x\n", MT7601U_FW_IDENTITY);
	/* Despite the label, IMILAB prints the word after its own "Vers"
	 * record (0x01007640: build 0x7640, version 0x0100), not Bluetooth
	 * coexistence data. */
	mt7601u_log_printf("\nBt Firmware Version 0x%x\n", __fw_version);
	mt7601u_log_printf("\nCPU clock: %d MHz\n", MT7601U_CPU_CLOCK_MHZ);
	/* The stock reset path masks SYS sources before BSP setup.  Keep this
	 * independent of the Andes CSR INT_MASK used by entry.S. */
	SYS_REG(0x220u) |= 0x10u;
	SYS_REG(0x508u) = 0u;
	SYS_REG(0x50Cu) = 0u;
	SYS_REG(0x534u) = 0u;
	SYS_REG(0x528u) = 0x15u;
	SYS_REG(0x514u) = 3u;
	SYS_REG(0x510u) = 0xF7u;
	SYS_REG(0x20u) |= 0x10000u;
	SYS_REG(0x418u) = 8u;
	SYS_REG(0x428u) = 8u;
	mt7601u_log_printf("Tick/Hz: %d (%dms, hw_tmr: %d)\n", 1000, 1,
			   MT7601U_HW_TIMER);
	SYS_REG(0x410u) = MT7601U_HW_TIMER;
	SYS_REG(0x418u) = 0x98u;
	SYS_REG(0x20u) |= 0x800u;
	SYS_REG(0x20u) &= ~0x20000u;
	/* IMILAB reads SYS+0x80 (0x400080) for this line. */
	mt7601u_log_printf("WLAN Setting %x\n", SYS_REG(0x80u));
	runtime->stage_mask |= MT7601U_STAGE_BOOT;
}
