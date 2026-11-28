#ifndef MT7601U_REKEY_H
#define MT7601U_REKEY_H

#include <stdint.h>

/* WoW config type 2: PTK, replay counter, ciphers and AID. Returns 0. */
uint32_t mt7601u_rekey_config(const uint8_t *payload, uint16_t length);
/* Wipe all key material (USB bus reset). */
void mt7601u_rekey_reset(void);
/* A data frame routed to the MCU while WoW is enabled and the host has not
 * been woken. rxwi may be null. */
void mt7601u_rekey_receive(const uint8_t *frame, unsigned length,
		uint32_t rxinfo, const uint8_t *rxwi);

#endif
