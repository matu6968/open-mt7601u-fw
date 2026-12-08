#ifndef MT7601U_USB_DESC_H
#define MT7601U_USB_DESC_H

#include <stdint.h>

/* Byte i of a configuration descriptor as sent to the host. With
 * full_speed_bulk set, every bulk endpoint's wMaxPacketSize reads as 0x0040.
 *
 * This mirrors BootROM 0x100c6c. GET_DESCRIPTOR(config) passes 0 and
 * GET_DESCRIPTOR(other speed config) passes 1; when that argument equals the
 * speed flag at SRAM 0xFCDA (1 = high speed, see mt7601u_usb_link_high_speed)
 * the ROM rewrites the bulk endpoints of its descriptor copy at 0xFC00 to 64
 * bytes, sends it, and restores 512. Its interrupt and isochronous endpoints
 * are left alone, so only bulk endpoints are patched here.
 *
 * length bounds the parse; a truncated descriptor is handled because bytes
 * at or past length are never requested. */
static inline uint8_t mt7601u_usb_config_byte(const uint8_t *config,
		uint32_t length, uint32_t i, int full_speed_bulk)
{
	uint32_t offset = 0u;

	while (full_speed_bulk != 0 && offset + 1u < length && config[offset] != 0u) {
		uint32_t next = offset + config[offset];

		if (i < next) {
			if (config[offset + 1u] == 5u && config[offset] >= 7u &&
			    offset + 3u < length && (config[offset + 3u] & 3u) == 2u) {
				if (i == offset + 4u)
					return 0x40u;
				if (i == offset + 5u)
					return 0x00u;
			}
			break;
		}
		offset = next;
	}
	return config[i];
}

/* Overlay the board's descriptor fields from the logical eFuse image, as
 * IMILAB FUN_4d44 does, so that a later USB reset reads back what the host
 * enumerated from BootROM. Applies only when the low nibble at 0x11 is 2.
 * Fields that describe the layout of the configuration descriptor (total
 * length, interface and endpoint counts) are not taken from eFuse: only the
 * single WLAN interface below is implemented. bos may be null when eFuse
 * block 0x20 was not read. */
static inline void mt7601u_usb_apply_efuse(const uint8_t *eeprom,
		uint8_t *device, uint8_t *config, uint8_t *bos)
{
	uint32_t i;

	if ((eeprom[0x11] & 0x0fu) != 2u)
		return;
	device[2] = eeprom[0x10];		/* bcdUSB, low byte */
	for (i = 0u; i < 6u; i++)		/* idVendor, idProduct, bcdDevice */
		device[8u + i] = eeprom[0x12u + i];
	for (i = 0u; i < 3u; i++)	/* iConfiguration, bmAttributes, bMaxPower */
		config[6u + i] = eeprom[0x1bu + i];
	config[17] = eeprom[0x1f];		/* iInterface */
	if (bos != (uint8_t *)0) {
		bos[8] = eeprom[0x22];		/* USB 2.0 extension attributes */
		bos[9] = eeprom[0x23];
	}
}

#endif
