#ifndef MT7601U_WOW_H
#define MT7601U_WOW_H

#include <stdint.h>

uint32_t mt7601u_wow_command(uint32_t command, const uint8_t *payload, uint16_t length);
uint32_t mt7601u_wow_status(void);
/* WoW feature 1 (enable) is on. */
int mt7601u_wow_enabled(void);
/* WoW feature 5: hold USB state over suspend (USB+0x68c bit 6). The bit
 * is also what IMILAB and BootROM pulse around an MCU reset. */
int mt7601u_wow_usb_hold(void);
/* RX is routed to the MCU (host state 1). */
int mt7601u_wow_routed(void);
/* The host has been signalled to wake. */
int mt7601u_wow_signalled(void);
/* WoW config type 1 event mask. */
uint32_t mt7601u_wow_events(void);
/* Signal the suspended host to wake, recording why. */
void mt7601u_wow_wake(uint32_t reason);
/* Station address and BSSID from WoW config type 3. */
void mt7601u_wow_addresses(const uint8_t **station, const uint8_t **bssid);
uint32_t mt7601u_wow_rx_count(void);
void mt7601u_wow_usb_arm(int enabled);
void mt7601u_wow_suspend(void);
void mt7601u_wow_reset(void);
/* A frame from the MCU RX ring; rxwi points at its RXWI (may be null). */
int mt7601u_wow_receive(const uint8_t *frame, unsigned length, uint32_t rxinfo,
		const uint8_t *rxwi);

#endif
