#include "mt7601u_cmd.h"
#include "mt7601u_runtime.h"
#include "mt7601u_wow.h"
#include "mt7601u_power.h"
#include "mt7601u_rekey.h"

#define FCE_ROUTE_MASK		(3u << 24)
#define FCE_ROUTE_MCU		(1u << 24)
#define USB_WAKE_ENABLE		(1u << 17)
#define SYS_USB_WAKE_SIGNAL	(1u << 7)
#define RX_ERRORS		(7u << 8)
#define RX_AMSDU		(1u << 11)
#define RX_PADDING		(1u << 14)
#define RX_DECRYPTED		(1u << 16)

static struct {
	uint8_t station[6];
	uint8_t bssid[6];
	uint8_t enabled, magic, associated, usb_method;
	uint8_t usb_armed, suspended, routed, signalled, woke;
	uint32_t saved_route;
	uint32_t rx_count;
	/* WoW config type 1 event mask (IMILAB 0xfb34) and the reason for
	 * the last wake (0xfb7c). */
	uint32_t events;
	uint32_t wake_reason;
	/* WoW feature 5 (IMILAB 0xfc01): hold USB state over suspend. */
	uint8_t usb_hold;
} wow;

/* Config type 1 event bits this image acts on: magic packet (required),
 * PTK renewal and GTK rekey failure. */
#define WOW_EVENT_MAGIC		(1u << 0)
#define WOW_EVENTS_SUPPORTED	(WOW_EVENT_MAGIC | (1u << 9) | (1u << 10))

/* IMILAB 0x2bb0/0x27d0 drop short routed buffers (under 0x35 bytes with
 * RXINFO and RXWI) and frames with CRC, ICV or MIC errors. */
#define RX_MIN_MPDU		(0x35u - 28u)
#define RX_CRC_ERROR		(1u << 8)
#define RX_ICV_ERROR		(1u << 9)
#define RX_MIC_ERROR		(1u << 10)


static uint32_t word(const uint8_t *value)
{
	return (uint32_t)value[0] | (uint32_t)value[1] << 8 |
		(uint32_t)value[2] << 16 | (uint32_t)value[3] << 24;
}

static void stop_routing(void)
{
	wow.suspended = 0;
	if (wow.routed) {
		WLAN_REG(0x80c) = (WLAN_REG(0x80c) & ~FCE_ROUTE_MASK) | wow.saved_route;
		wow.routed = 0;
	}
	if (wow.signalled) {
		SYS_REG(0x80) &= ~SYS_USB_WAKE_SIGNAL;
		wow.signalled = 0;
	}
}

uint32_t mt7601u_wow_command(uint32_t command, const uint8_t *payload, uint16_t length)
{
	if (command == CMD_WOW_CONFIG) {
		/* IMILAB cmd_wow_config logs the type it was given. */
		if (length >= 4u)
			mt7601u_log_printf("WoW config type: %d\n", word(payload));
		if (!wow.enabled || wow.routed || length < 4u)
			return 1;
		switch (word(payload)) {
		case 2: /* PTK, replay counter, cipher, AID. */
			return mt7601u_rekey_config(payload, length);
		case 1: /* Magic detection plus optional rekey wake events. */
			if (length != 16u || word(payload + 4) != 1u ||
			    (word(payload + 8) & WOW_EVENT_MAGIC) == 0u ||
			    (word(payload + 8) & ~WOW_EVENTS_SUPPORTED) != 0u ||
			    word(payload + 12) != 0u)
				return 1;
			wow.magic = 1;
			wow.events = word(payload + 8);
			return 0;
		case 3: /* Station address, BSSID, connected. */
			if (length != 20u || word(payload + 16) != 1u ||
			    (payload[4] & 1u) || (payload[10] & 1u))
				return 1;
			for (unsigned i = 0; i < 6; i++) {
				wow.station[i] = payload[4 + i];
				wow.bssid[i] = payload[10 + i];
			}
			wow.associated = 1;
			return 0;
		default:
			return 1;
		}
	}

	if (length != 8u)
		return 1;
	/* IMILAB cmd_wow_feature (ILM 0x1dc8) logs before any validation. */
	mt7601u_log_printf("Feature Enable parameter: %d, option: %d \n",
			   word(payload), word(payload + 4));
	if (word(payload + 4) > 1u)
		return 1;
	uint32_t option = word(payload + 4);
	switch (word(payload)) {
	case 1: /* Enable. */
		stop_routing();
		wow.enabled = (uint8_t)option;
		wow.magic = wow.associated = wow.usb_method = 0;
		wow.events = 0;
		wow.woke = 0;
		if (option)
			wow.rx_count = 0;
		return 0;
	case 3: /* Switch RX between host and MCU. */
		if (!option) {
			mt7601u_log_printf("host state 0\n");
			stop_routing();
			mt7601u_power_host_awake();
			return 0;
		}
		mt7601u_log_printf("host state 1 traffic switch\n");
		if (!wow.enabled || !wow.magic || !wow.associated || !wow.usb_method)
			return 1;
		if (!wow.routed) {
			uint32_t route = WLAN_REG(0x80c);

			wow.saved_route = route & FCE_ROUTE_MASK;
			WLAN_REG(0x80c) = (route & ~FCE_ROUTE_MASK) | FCE_ROUTE_MCU;
			wow.routed = 1;
		}
		return 0;
	case 4: /* USB in-band wake. */
		if (!wow.enabled || wow.routed || option != 1u)
			return 1;
		wow.usb_method = 1;
		return 0;
	case 5: /* Hold USB state over suspend (IMILAB cmd_wow_feature 5). */
		wow.usb_hold = (uint8_t)option;
		return 0;
	default:
		return 1;
	}
}

uint32_t mt7601u_wow_status(void)
{
	return 0x574f5700u | ((uint32_t)wow.routed << 1) | wow.woke;
}

int mt7601u_wow_enabled(void)
{
	return wow.enabled != 0u;
}

int mt7601u_wow_usb_hold(void)
{
	return wow.usb_hold != 0u;
}

int mt7601u_wow_routed(void)
{
	return wow.routed != 0u;
}

int mt7601u_wow_signalled(void)
{
	return wow.signalled != 0u;
}

void mt7601u_wow_addresses(const uint8_t **station, const uint8_t **bssid)
{
	*station = wow.station;
	*bssid = wow.bssid;
}

uint32_t mt7601u_wow_rx_count(void)
{
	return wow.rx_count;
}

void mt7601u_wow_usb_arm(int enabled)
{
	/* The controller may clear the hardware enable bit on USB suspend. */
	wow.usb_armed = enabled != 0;
	if (!enabled)
		stop_routing();
}

void mt7601u_wow_suspend(void)
{
	wow.suspended = wow.usb_armed && wow.routed;
}

void mt7601u_wow_reset(void)
{
	mt7601u_wow_usb_arm(0);
	wow.enabled = wow.magic = wow.associated = wow.usb_method = 0;
	wow.events = 0;
	/* IMILAB keeps feature 5 and keys until reboot; a bus reset ends the
	 * session here. */
	wow.usb_hold = 0;
	mt7601u_rekey_reset();
}

static int equal_address(const uint8_t *first, const uint8_t *second)
{
	for (unsigned i = 0; i < 6; i++)
		if (first[i] != second[i])
			return 0;
	return 1;
}

static int magic_payload(const uint8_t *payload, unsigned length)
{
	static const uint8_t sync[6] = { 255, 255, 255, 255, 255, 255 };

	for (; length >= 102u; length--, payload++) {
		unsigned i;

		if (!equal_address(payload, sync))
			continue;
		for (i = 1; i <= 16; i++)
			if (!equal_address(payload + i * 6u, wow.station))
				break;
		if (i == 17)
			return 1;
	}
	return 0;
}

static int is_magic_frame(const uint8_t *frame, unsigned length, uint32_t rxinfo)
{
	unsigned header = 24u;

	/* Infrastructure data from the associated AP. Check the MAC verdict
	 * before examining any protected payload. */
	if (length < header || (rxinfo & (RX_ERRORS | RX_AMSDU)) ||
	    (frame[0] & 0x7fu) != 0x08u || (frame[1] & 7u) != 2u ||
	    (frame[22] & 15u) ||
	    ((frame[1] & 0x40u) && !(rxinfo & RX_DECRYPTED)) ||
	    !equal_address(frame + 10, wow.bssid) ||
	    (!(frame[4] & 1u) && !equal_address(frame + 4, wow.station)))
		return 0;
	if (frame[0] & 0x80u)
		header += (frame[1] & 0x80u) ? 6u : 2u;
	if (length < header + 8u)
		return 0;
	/* MPDU length excludes the optional L2 alignment pad. */
	const uint8_t *payload = frame + header + ((rxinfo & RX_PADDING) ? 2u : 0u);
	return magic_payload(payload, length - header);
}

uint32_t mt7601u_wow_events(void)
{
	return wow.events;
}

/* USB wake sequence from IMILAB's in-band wake at ILM 0x3568. Only a
 * suspended host with remote wake armed can be signalled. */
void mt7601u_wow_wake(uint32_t reason)
{
	if (!wow.suspended || wow.signalled)
		return;
	wow.wake_reason = reason;
	mt7601u_log_printf("Enable USB remote capability BIT17 \n");
	USB_DMA_CFG |= USB_WAKE_ENABLE;
	SYS_REG(0x80) |= SYS_USB_WAKE_SIGNAL;
	mt7601u_log_printf("0x238:%08x, 0x1200:%08x\n", USB_DMA_CFG,
			   WLAN_REG(0x1200));
	wow.signalled = 1;
	wow.woke = 1;
}

/* IMILAB 0x2bb0/0x27d0 for frames it goes on to inspect. */
static int routed_frame_valid(unsigned length, uint32_t rxinfo)
{
	if (length < RX_MIN_MPDU || (rxinfo & RX_CRC_ERROR) != 0u)
		return 0;
	if ((rxinfo & RX_ICV_ERROR) != 0u) {
		mt7601u_log_printf("IcvErr \n");
		return 0;
	}
	if ((rxinfo & RX_MIC_ERROR) != 0u) {
		mt7601u_log_printf("MicErr \n");
		return 0;
	}
	return 1;
}

int mt7601u_wow_receive(const uint8_t *frame, unsigned length, uint32_t rxinfo,
		const uint8_t *rxwi)
{
	if (!wow.routed)
		return 0;
	if (wow.suspended)
		wow.rx_count++;
	if (wow.suspended && !wow.signalled && is_magic_frame(frame, length, rxinfo))
		mt7601u_wow_wake(1u);
	/* IMILAB 0x2bb0 stops processing routed frames once the host has been
	 * signalled. Data frames go to the WoW rekey path (0x3668) and then,
	 * like management frames, to advanced power saving. */
	if (!wow.signalled && routed_frame_valid(length, rxinfo)) {
		if (wow.enabled && ((frame[0] >> 2) & 3u) == 2u)
			mt7601u_rekey_receive(frame, length, rxinfo, rxwi);
		if (!wow.signalled)
			mt7601u_power_receive(frame, length, rxinfo);
	}
	return 1;
}
