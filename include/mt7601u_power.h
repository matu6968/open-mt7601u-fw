#ifndef MT7601U_POWER_H
#define MT7601U_POWER_H

#include <stdint.h>

/* MCU command 20 (CMD_POWER_SAVING_OP) sub-functions, payload word 0. */
enum mt7601u_power_op {
	POWER_OP_SLEEP = 0x30,		/* Sleep now; word 1 = mode. */
	POWER_OP_SYS_SETUP = 0x31,	/* SYS+0x80 |= 0x13. */
	POWER_OP_SLEEP_TBTT = 0x32,	/* Sleep until shortly before a TBTT. */
	POWER_OP_TBTT_CLEAR = 0x33,
	POWER_OP_ADVANCED = 0x34,	/* Start advanced power saving. */
	POWER_OP_ADVANCED_STOP = 0x35,
};

/* Command 20 handler. Sleeps requested here run later from
 * mt7601u_power_service(), after the command response. */
uint32_t mt7601u_power_command(const uint8_t *payload, uint16_t length);
/* FUN_SET POWER_SAVE_MODE, already normalized to 1..5. */
void mt7601u_power_set_mode(uint8_t mode);
uint8_t mt7601u_power_mode(void);
/* Foreground loop, task level with GIE enabled: runs a requested sleep, or
 * sleeps while USB is suspended without WoW or advanced power saving. */
void mt7601u_power_service(void);
/* Interrupt context, before source dispatch. Returns the SYS sources it
 * handled. */
uint32_t mt7601u_power_irq(uint32_t pending);
/* USB suspend and resume/reset events, interrupt context. */
void mt7601u_power_usb_suspend(void);
void mt7601u_power_usb_resume(void);

/* A frame routed to the MCU (WoW host state 1), before the host is woken. */
void mt7601u_power_receive(const uint8_t *frame, unsigned length,
		uint32_t rxinfo);
/* Our AID, from WoW config type 2. */
void mt7601u_power_set_aid(uint16_t aid);
/* WoW host state 0: the host owns RX again. */
void mt7601u_power_host_awake(void);

#endif
