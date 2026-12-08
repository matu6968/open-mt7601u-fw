#include "mt7601u_runtime.h"
#include "mt7601u_power.h"
#include "mt7601u_rf_bbp.h"
#include "mt7601u_wow.h"
#ifdef __NDS32__
#include <nds32_intrinsic.h>
#endif

/* MCU power saving, after IMILAB's command 20 handler (ILM 0xb290), its
 * sleep wrapper (0xb1d0) and sleep sequence (0xac08).
 *
 * Differences from IMILAB:
 * - IMILAB sleeps inside the command handler and answers after waking.
 *   Here commands run in the FCE service with GIE clear, and the interrupt
 *   path shares that service, so the command records the request and the
 *   foreground loop sleeps after the response has gone out.
 * - IMILAB runs a 1 ms tick (SYS source 12) permanently. Calibration here
 *   owns hardware timer 0 and requires source 12 disabled, so the tick runs
 *   only while advanced power saving is active (command 20 0x34 to 0x35).
 * - IMILAB transmits each null frame from a stack copy. Here it goes out
 *   from a runtime DMA buffer; as in IMILAB, a busy ring drops the frame
 *   with the dequeue-failure message.
 * - Channel-switch handling in the beacon path and the 10 s WoW keepalive
 *   null frame are not part of power saving and are not ported. */

#define SYS_WAKE_STATUS		0x25Cu	/* Write-1 acknowledge. */
#define SYS_WAKE_TIMER		0x88u	/* Bits 23:0 microseconds, 31 arm. */
#define SYS_TIMER_STATUS	0x400u
#define SYS_TIMER_CTRL		0x418u
#define WLAN_TBTT_TIMER		0x1124u	/* Time to the next TBTT, 64 us units. */
#define WLAN_MAC_SYS_CTRL	0x1004u
#define WLAN_PBF_INT_STA	0x0414u	/* Bit 17 starts a beacon window. */

#define SOURCE_PBF		(1u << 0)
#define SOURCE_TICK		(1u << 12)

#define SOURCE_WLAN		(1u << 1)
#define SOURCE_USB		(1u << 2)
#define SOURCE_WAKE		(1u << 15)
/* IMILAB 0xb1d0: the USB source wakes the MCU unless WoW feature 5 holds
 * USB during advanced power saving. */
#define SLEEP_SOURCES		(SOURCE_WAKE | SOURCE_USB | SOURCE_WLAN)

#define TIMER_POLL_LIMIT	100000u
/* IMILAB 0xb4ac: sleep for the rest of a ~95 ms period after the window. */
#define WINDOW_PERIOD_US	95000u

/* 802.11 header fields the beacon and data paths read. */
#define FC_SUBTYPE_TYPE_MASK	0xf0u
#define FC_BEACON		0x80u
#define FC_TYPE(fc)		(((fc) >> 2) & 3u)
#define FC_TYPE_MGMT		0u
#define FC_TYPE_DATA		2u
#define FC1_MORE_DATA		0x20u
#define IE_TIM			5u
#define BEACON_IE_OFFSET	36u
#define RXINFO_U2M		(1u << 4)
#define RXINFO_MCAST_BCAST	(3u << 5)
#define NULL_FRAME_BYTES	24u

static struct {
	/* IMILAB 0xca7c: sleep mode for USB suspend, FUN_SET 3. Default 5. */
	uint8_t mode;
	/* IMILAB 0xf7dc: set by USB suspend, cleared by resume. */
	volatile uint8_t usb_suspended;
	/* IMILAB 0xf89a/0xf89b: inside the sleep sequence / interrupt seen. */
	volatile uint8_t sleeping;
	volatile uint8_t woke;
	/* IMILAB 0xf898: wake event (SYS+0x25c bit 12) before standby. */
	volatile uint8_t wake_event;
	/* IMILAB 0xf7d8: shortened delay loop while the WLAN clock is slow. */
	uint8_t fast_delay;
	/* Sleep requested by command 20, run by the foreground loop. */
	volatile uint8_t request;
	uint8_t request_mode;
	uint32_t request_time;
	/* Advanced power saving (IMILAB 0xfbf0, 0xfbf4, 0xfbf5, 0xfbf8,
	 * 0xfbfc, 0xcbcb). */
	uint8_t advanced;
	uint8_t advanced_param1;
	uint8_t window_mode;
	volatile uint8_t window_wake;
	uint32_t window_ms;
	uint32_t advanced_param2;
	/* IMILAB 0xf7c8 tick count and its window timer at 0xfc04. */
	volatile uint32_t ticks;
	uint8_t tick_on;
	volatile uint8_t window_armed;
	volatile uint32_t window_deadline;
	/* TIM mode: AID from WoW config 2 (0xfb24); last TIM (0xfb26-0xfb29);
	 * BMC, pending unicast and back-to-sleep flags (0xfbf1-0xfbf3). */
	uint16_t aid;
	uint8_t tim_dtim_count;
	uint8_t tim_dtim_period;
	uint8_t tim_bmc;
	uint8_t tim_to_me;
	uint8_t ps_bmc;
	uint8_t ps_pending;
	uint8_t ps_sleep;
	/* Null frame sequence (0xfb3e), wraps at 256 as in IMILAB. */
	uint8_t null_seq;
	/* Mode 5 wake: polls until each clock-ready bit, for the log. */
	uint16_t xtal_polls;
	uint16_t pll_polls;
	/* SYS+0x25c bits seen by the interrupt path since the last sleep. */
	volatile uint32_t wake_status;
} power = { .mode = 5u };

/* Times a host request or bus reset ended a USB suspend. */
static volatile uint32_t host_returns;

static uint32_t irq_save(void)
{
#ifdef __NDS32__
	uint32_t psw = __nds32__mfsr(__NDS32_REG_PSW__);

	__nds32__setgie_dis();
	__nds32__dsb();
	return psw;
#else
	return 0u;
#endif
}

static void irq_restore(uint32_t psw)
{
#ifdef __NDS32__
	__nds32__dsb();
	if ((psw & 1u) != 0u)
		__nds32__setgie_en();
#else
	(void)psw;
#endif
}

/* IMILAB 0x4d0c: count x 10 iterations, or ((count + 31) / 32) x 8
 * while the WLAN clock is slowed for mode 5. */
static void power_delay(uint32_t count)
{
	uint32_t inner;

	if (!power.fast_delay) {
		for (; count != 0u; count--)
			for (inner = 10u; inner != 0u; inner--)
				__asm__ volatile ("nop");
	} else {
		for (count = (count + 31u) >> 5; count != 0u; count--)
			for (inner = 8u; inner != 0u; inner--)
				__asm__ volatile ("nop");
	}
}

/* IMILAB 0x4824 waits on its 1 ms tick count. With the tick off, poll
 * hardware timer 0 (1 ms per expiry, FUN_4a58 setup) as calibration does. */
static void wait_ms(uint32_t ms)
{
	uint32_t n;

	if (power.tick_on) {
		uint32_t start = power.ticks;

		/* Bounded: the tick needs GIE, which a caller may hold off. */
		for (n = 0u; n < TIMER_POLL_LIMIT * ms &&
				power.ticks - start < ms; n++)
			;
		return;
	}
	for (; ms != 0u; ms--) {
		SYS_REG(SYS_TIMER_STATUS) = 0x11u;
		for (n = 0u; n < TIMER_POLL_LIMIT &&
				(SYS_REG(SYS_TIMER_STATUS) & 1u) == 0u; n++)
			;
	}
	SYS_REG(SYS_TIMER_STATUS) = 0x11u;
}

static void arm_wake_timer(uint32_t time)
{
	if (time != 0u)
		SYS_REG(SYS_WAKE_TIMER) = (time +
			(SYS_REG(SYS_WAKE_TIMER) & 0xff000000u)) | 0x80000000u;
}

static void standby(int wake_grant)
{
#ifdef __NDS32__
	__asm__ volatile ("" ::: "memory");
	if (wake_grant)
		__nds32__standby_wake_grant();
	else
		__nds32__standby_no_wake_grant();
	__asm__ volatile ("" ::: "memory");
#else
	(void)wake_grant;
#endif
}

/* Mode 5: also power down the WLAN core and slow its clock (IMILAB
 * 0xac7a-0xaf3a). */
static void deep_sleep(uint32_t time)
{
	uint32_t saved_80 = WLAN_REG(0x80u), saved_c0 = WLAN_REG(0xC0u);
	uint32_t saved_04 = WLAN_REG(0x04u), saved_708 = WLAN_REG(0x708u);
	uint32_t saved_20 = WLAN_REG(0x20u), saved_78 = WLAN_REG(0x78u);
	uint32_t saved_720 = WLAN_REG(0x720u);
	uint32_t n;

	WLAN_REG(0x80u) = 0xF0210000u;
	WLAN_REG(0xC0u) = 0xFF000000u;
	WLAN_REG(0x04u) = 0x10u;
	WLAN_REG(0x708u) = 200u;
	WLAN_REG(0x3Cu) = 0x01800080u;
	WLAN_REG(0x20u) = 0x00C2DFC0u;
	power.fast_delay = 1u;
	power_delay(5u);
	WLAN_REG(0x20u) = 0x00C2DF80u;
	WLAN_REG(0x78u) = 0x80000000u;
	WLAN_REG(0x720u) = 4u;
	WLAN_REG(0x3Cu) = 0x019C0080u;
	power_delay(5u);
	WLAN_REG(0x3Cu) = 0x019C0090u;
	power_delay(10u);
	WLAN_REG(0x3Cu) = 0x01940090u;
	power_delay(10u);
	WLAN_REG(0x3Cu) = 0x01840090u;
	power_delay(10u);
	arm_wake_timer(time);
	standby(0);

	power.sleeping = 0u;
	power.woke = 0u;
	if (power.tick_on)
		SYS_INT_ENABLE |= SOURCE_TICK;
	SYS_REG(SYS_TIMER_CTRL) |= 0x80u;
	WLAN_REG(0x3Cu) = 0x01940090u;
	power_delay(0x898u);
	WLAN_REG(0x3Cu) = 0x019C0090u;
	power_delay(10u);
	WLAN_REG(0x3Cu) = 0x01980090u;
	WLAN_REG(0x20u) = 0x00C0DFC0u;
	for (n = 0u; (SYS_REG(0x20u) & 0x00400000u) == 0u; n++) {
		power_delay(4u);
		if (n == 2001u)
			break;
	}
	power.xtal_polls = (uint16_t)n;
	WLAN_REG(0x20u) = 0x00C0DFC8u;
	for (n = 0u; (SYS_REG(0x20u) & 0x00800000u) == 0u; n++) {
		power_delay(4u);
		if (n == 3001u)
			break;
	}
	power.pll_polls = (uint16_t)n;
	WLAN_REG(0x3Cu) = 0u;
	WLAN_REG(0x80u) = saved_80;
	WLAN_REG(0xC0u) = saved_c0;
	WLAN_REG(0x04u) = saved_04;
	WLAN_REG(0x708u) = saved_708;
	WLAN_REG(0x20u) = saved_20;
	WLAN_REG(0x78u) = saved_78;
	WLAN_REG(0x720u) = saved_720;
	power.fast_delay = 0u;
}

/* Modes 1-4: gate SYS clocks, then standby (IMILAB 0xaf3e-0xb1a0). */
static void light_sleep(uint32_t mode, uint32_t time)
{
	uint32_t saved_208, saved_c0;
	static const uint16_t clock_select[] = { 0x8001u, 0xC001u, 0xE301u, 0xEF01u };

	SYS_REG(0x38u) = (SYS_REG(0x38u) & ~0x1FFFu) |
		((SYS_REG(0x64u) & 0x10000000u) != 0u ? 0x13u : 0x27u);
	saved_208 = SYS_REG(0x208u);
	SYS_REG(0x208u) = SYS_REG(0x208u) & 0xFFFFEF37u;
	if (mode >= 3u) {
		SYS_REG(0x80u) &= ~0x10u;
		power_delay(5u);
	}
	saved_c0 = SYS_REG(0xC0u);
	SYS_REG(0x80u) &= ~2u;
	SYS_REG(0xC0u) &= ~2u;
	power_delay(5u);
	SYS_REG(0x80u) &= ~1u;
	SYS_REG(0xC0u) &= ~1u;
	SYS_INT_ENABLE |= SOURCE_WAKE;
	SYS_REG(0x258u) = (SYS_REG(0x258u) & 0xF0FFFFFFu) | 0x0A000000u;
	arm_wake_timer(time);
	SYS_REG(0x80u) |= 0x40u;
	SYS_REG(0x04u) &= ~4u;
	SYS_REG(0x20u) |= 0x1000u;
	SYS_REG(0x80u) |= 0x20u;
	SYS_REG(0x3Cu) = (SYS_REG(0x3Cu) & 0xF0000000u) + clock_select[mode - 1u];
	/* A wake event between arming and here cancels the standby. */
	power.wake_event = 0u;
	if (!power.wake_event)
		standby(1);

	if (power.tick_on) {
		power.ticks += time / 1000u;
		SYS_INT_ENABLE |= SOURCE_TICK;
	}
	SYS_REG(SYS_TIMER_CTRL) |= 0x80u;
	if (mode >= 3u)
		SYS_REG(0x80u) |= 0x10u;
	SYS_REG(0x80u) |= 2u;
	SYS_REG(0x80u) |= 1u;
	SYS_REG(0xC0u) = saved_c0;
	SYS_REG(0x20u) &= ~0x1000u;
	SYS_REG(0x80u) &= ~0x20u;
	SYS_REG(0x3Cu) = 0u;
	SYS_REG(0x208u) = saved_208;
}

/* IMILAB 0xac08. time is in microseconds; zero waits for an interrupt. */
static void mcu_sleep(uint32_t mode, uint32_t time)
{
	power.sleeping = 1u;
	power.woke = 0u;
	SYS_INT_ENABLE &= ~SOURCE_TICK;
	SYS_REG(SYS_TIMER_CTRL) &= ~0x80u;
	SYS_REG(0x258u) = (SYS_REG(0x258u) & 0xF0FFFFFFu) | 0x0A000000u;
	if (mode == 5u)
		deep_sleep(time);
	else if (mode >= 1u && mode <= 4u)
		light_sleep(mode, time);
	/* Any other mode returns here without sleeping, as in IMILAB. */
	power.sleeping = 0u;
	power.woke = 0u;
	SYS_REG(0x20u) |= 0x40u;
}

static uint32_t sleep_sources(void)
{
	return mt7601u_wow_usb_hold() && power.advanced ?
		SLEEP_SOURCES & ~SOURCE_USB : SLEEP_SOURCES;
}

/* IMILAB 0xb1d0. A sleep for USB suspend is skipped if the host returns
 * before it starts. */
static void power_sleep(uint32_t mode, uint32_t time, int for_suspend)
{
	uint32_t saved = SYS_INT_ENABLE;

	mt7601u_log_printf("power: sleep mode=%u time=%u\n", mode, time);
	power.wake_status = 0u;
	SYS_INT_ENABLE = 0u;
	/* Set before any wake source can interrupt, unlike IMILAB: the
	 * interrupt path then arms the 1 ms wake timer, so a wake that arrives
	 * ahead of the standby does not leave the MCU asleep. */
	power.sleeping = 1u;
	SYS_INT_ENABLE = sleep_sources();
	if (for_suspend && !power.usb_suspended) {
		power.sleeping = 0u;
		SYS_INT_ENABLE = saved;
		mt7601u_log_printf("power: sleep skipped\n");
		return;
	}
	mcu_sleep(mode, time);
	SYS_INT_ENABLE = saved;
	if (mode == 5u)
		mt7601u_log_printf("power: deep xtal=%u pll=%u\n",
			power.xtal_polls, power.pll_polls);
	WLAN_REG(WLAN_MAC_SYS_CTRL) = 0xCu;
	if (power.advanced) {
		struct mt7601u_rf_bbp_ports ports;
		uint8_t value = 0u;

		/* Linux may hold the shared RF/BBP ports; borrow them as the
		 * calibration commands do. */
		if (mt7601u_rf_bbp_save_ports(&ports) == MT7601U_RF_BBP_OK) {
			(void)mt7601u_rf_write(0u, 4u, 10u);
			(void)mt7601u_rf_write(0u, 5u, 0x20u);
			(void)mt7601u_rf_read(0u, 4u, &value);
			(void)mt7601u_rf_write(0u, 4u, value | 0x80u);
			(void)mt7601u_rf_bbp_restore_ports(&ports);
		}
		wait_ms(2u);
	}
	mt7601u_log_printf("power: wake status=%x usb=%x\n", power.wake_status,
		USB_CMD_630);
}

/* The sleep mode for USB suspend (FUN_SET 3, default 5). Entering mode 5 with
 * WLAN enabled, on a bus in use, lost USB for good, so use light sleep while
 * it is enabled. Linux disables WLAN before it suspends the port. */
static uint32_t suspend_mode(void)
{
	return power.mode == 5u && (WLAN_REG(0x80u) & 1u) != 0u ?
		1u : power.mode;
}

/* The suspend event may be old, or the bus may have resumed without an event:
 * look for start-of-frame packets, which a suspended bus does not carry. */
static int bus_active(void)
{
	mt7601u_usb_sof_clear();
	wait_ms(2u);
	return mt7601u_usb_sof_seen();
}

static uint32_t payload_word(const uint8_t *payload, uint16_t length,
		unsigned index)
{
	const uint8_t *p = payload + index * 4u;

	/* IMILAB reads past a short payload; read bytes not sent as zero. */
	if ((uint32_t)length < (index + 1u) * 4u)
		return 0u;
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 |
		(uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
}

static void request_sleep(uint32_t mode, uint32_t time)
{
	power.request_mode = (uint8_t)mode;
	power.request_time = time;
	power.request = 1u;
}

/* IMILAB 0x254 for its window timer; the ISR and foreground both arm it. */
static void arm_window(void)
{
	uint32_t psw = irq_save();

	power.window_deadline = power.ticks + power.window_ms;
	power.window_armed = 1u;
	irq_restore(psw);
}

/* The 1 ms tick (IMILAB 0x47a8 handler) and, in window mode, the PBF
 * source whose bit 17 opens each beacon window (IMILAB 0xabb4). */
static void advanced_sources(int on)
{
	uint32_t psw = irq_save();

	if (on) {
		if (!power.tick_on) {
			SYS_REG(SYS_TIMER_STATUS) = 0x11u;
			SYS_REG(SYS_TIMER_CTRL) |= 0x80u;
			power.tick_on = 1u;
			SYS_INT_ENABLE |= SOURCE_TICK;
		}
		if (power.window_mode == 1u)
			SYS_INT_ENABLE |= SOURCE_PBF;
		else
			SYS_INT_ENABLE &= ~SOURCE_PBF;
	} else {
		SYS_INT_ENABLE &= ~(SOURCE_TICK | SOURCE_PBF);
		power.tick_on = 0u;
		power.window_armed = 0u;
		SYS_REG(SYS_TIMER_STATUS) = 0x11u;
	}
	irq_restore(psw);
}

static int same_address(const uint8_t *a, const uint8_t *b)
{
	unsigned i;

	for (i = 0u; i < 6u; i++)
		if (a[i] != b[i])
			return 0;
	return 1;
}

/* IMILAB SendNullFrame (ILM 0x3440): a null-data frame to the AP with the
 * PM bit, ToDS, and an 8-bit sequence number. */
static void send_null_frame(unsigned pm)
{
	const uint8_t *station, *bssid;
	uint8_t frame[NULL_FRAME_BYTES];
	unsigned i;

	mt7601u_wow_addresses(&station, &bssid);
	for (i = 0u; i < NULL_FRAME_BYTES; i++)
		frame[i] = 0u;
	frame[0] = 0x48u;
	frame[1] = (uint8_t)(1u | (pm & 1u) << 4);
	for (i = 0u; i < 6u; i++) {
		frame[4 + i] = bssid[i];
		frame[10 + i] = station[i];
		frame[16 + i] = bssid[i];
	}
	frame[22] = (uint8_t)(power.null_seq << 4);
	frame[23] = (uint8_t)(power.null_seq >> 4);
	power.null_seq++;
	if (mt7601u_cpu_tx(frame, NULL_FRAME_BYTES, 0xFFu, 0u))
		mt7601u_log_printf("%s, apiQU_Dequeue fail!\n", "SendNullFrame");
}

/* IMILAB 0x2cbc: DTIM count and period, the broadcast/multicast bit (only
 * at DTIM), and whether the partial virtual bitmap has our AID. */
static void parse_tim(const uint8_t *ie)
{
	uint32_t aid = power.aid;
	uint32_t offset = ie[4] & 0xFEu;
	uint32_t last = (offset + ((uint32_t)ie[1] - 4u)) & 0xFFu;

	power.tim_dtim_count = ie[2];
	power.tim_dtim_period = ie[3];
	power.tim_bmc = (uint8_t)(ie[2] == 0u && (ie[4] & 1u) != 0u);
	if (aid < offset * 8u || (last + 1u) * 8u <= aid)
		power.tim_to_me = 0u;
	else
		power.tim_to_me = (uint8_t)((ie[5 + (aid >> 3) - offset] >>
			(aid & 7u)) & 1u);
}

/* IMILAB 0x2980/0x2d40: in TIM mode, a beacon from our BSS announcing
 * unicast traffic for us gets a PM=0 null frame so the AP delivers it. */
static void receive_beacon(const uint8_t *frame, unsigned length)
{
	const uint8_t *station, *bssid;
	unsigned offset = BEACON_IE_OFFSET;

	mt7601u_wow_addresses(&station, &bssid);
	(void)station;
	if ((frame[0] & FC_SUBTYPE_TYPE_MASK) != FC_BEACON ||
	    !same_address(frame + 10, bssid))
		return;
	for (;;) {
		unsigned size;

		if (offset + 2u > length)
			break;
		size = frame[offset + 1];
		if (offset + size + 2u > length)
			break;
		/* A channel switch ends the walk without a decision. */
		if (frame[offset] == 0x25u && size == 3u)
			return;
		if (frame[offset] == IE_TIM && size >= 4u &&
		    same_address(frame + 16, bssid)) {
			parse_tim(frame + offset);
			mt7601u_log_printf("MessageToMe:%d, BMC:%d, DtimCnt:%d, Dtim:%d \n",
				power.tim_to_me, power.tim_bmc,
				power.tim_dtim_count, power.tim_dtim_period);
		}
		offset += size + 2u;
	}
	if ((power.tim_bmc || power.tim_to_me) && mt7601u_wow_routed() &&
	    power.tim_to_me) {
		mt7601u_log_printf("\x1b[31m[Beacon U2M wakeup] %d\x1b[m\n",
			SYS_REG(0x94u));
		send_null_frame(0u);
	}
	power.ps_bmc = power.tim_bmc;
	power.ps_pending = power.tim_to_me;
	power.ps_sleep = 0u;
}

/* IMILAB 0x2ae8: once the AP's last buffered unicast frame (no MoreData)
 * arrives, or if no traffic was announced, a PM=1 null frame returns the
 * station to power save. */
static void receive_data(const uint8_t *frame, uint32_t rxinfo)
{
	if ((rxinfo & RXINFO_MCAST_BCAST) == 0u && (rxinfo & RXINFO_U2M) != 0u &&
	    (frame[1] & FC1_MORE_DATA) == 0u)
		power.ps_pending = 0u;
	power.ps_sleep = (uint8_t)!(power.tim_to_me && power.ps_pending &&
		power.ps_bmc);
	if (power.ps_sleep)
		send_null_frame(1u);
}

void mt7601u_power_receive(const uint8_t *frame, unsigned length,
		uint32_t rxinfo)
{
	/* wow.c has applied IMILAB's routed-frame filter (0x2bb0, 0x27d0). */
	if (!power.advanced || power.window_mode != 0u)
		return;
	if (FC_TYPE(frame[0]) == FC_TYPE_MGMT)
		receive_beacon(frame, length);
	else if (FC_TYPE(frame[0]) == FC_TYPE_DATA)
		receive_data(frame, rxinfo);
}

void mt7601u_power_set_aid(uint16_t aid)
{
	power.aid = aid;
}

void mt7601u_power_host_awake(void)
{
	/* IMILAB host state 0 cancels the window timer and its re-arm. */
	power.window_armed = 0u;
	power.window_wake = 0u;
}

uint32_t mt7601u_power_command(const uint8_t *payload, uint16_t length)
{
	uint32_t op, value;

	if (length < 8u)
		return 1u;
	op = payload_word(payload, length, 0u);
	value = payload_word(payload, length, 1u);
	switch (op) {
	case POWER_OP_SLEEP:
		request_sleep(value & 0xFFu, 0u);
		return 0u;
	case POWER_OP_SYS_SETUP:
		SYS_REG(0x80u) |= 0x13u;
		return 0u;
	case POWER_OP_SLEEP_TBTT: {
		/* Words 2 and 3 scale (word 3 - 1) ms by word 2: the beacon
		 * periods to skip. Mode margins are IMILAB's. */
		uint32_t margin = value == 1u ? 2u : value == 2u ? 200u :
			value == 3u || value == 4u ? 2000u :
			value == 5u ? 5500u : 0u;
		int32_t time = (int32_t)((WLAN_REG(WLAN_TBTT_TIMER) << 6) -
			110000u + (payload_word(payload, length, 3u) * 1000u - 1000u) *
			payload_word(payload, length, 2u) - margin);

		/* IMILAB also sets a flag here (0xf899) that nothing reads. */
		if (time > 0)
			request_sleep(value & 0xFFu, (uint32_t)time);
		return 0u;
	}
	case POWER_OP_TBTT_CLEAR:
		/* Clears the 0xf899 flag; no effect. */
		return 0u;
	case POWER_OP_ADVANCED: {
		uint32_t param2 = payload_word(payload, length, 2u);
		uint32_t param3 = payload_word(payload, length, 3u);
		uint32_t param4 = payload_word(payload, length, 4u);
		uint32_t window_mode = payload_word(payload, length, 5u);
		int32_t window_ms = 0;

		if (window_mode == 1u) {
			window_ms = (int32_t)payload_word(payload, length, 6u);
			if (window_ms > 60)
				window_ms = 60;
			else if (window_ms < 20)
				window_ms = 20;
		} else {
			window_mode = 0u;
		}
		power.advanced = 1u;
		power.advanced_param1 = (uint8_t)value;
		power.advanced_param2 = param2;
		power.window_mode = (uint8_t)window_mode;
		power.window_ms = (uint32_t)window_ms;
		mt7601u_log_printf("buffer[1]:%d\n", value);
		mt7601u_log_printf("buffer[2]:%d\n", param2);
		mt7601u_log_printf("buffer[3]:%d\n", param3);
		mt7601u_log_printf("buffer[4]:%d\n", param4);
		mt7601u_log_printf("buffer[5]:%d\n", window_mode);
		mt7601u_log_printf("buffer[6]:%d\n", (uint32_t)window_ms);
		(void)param3;
		(void)param4;
		advanced_sources(1);
		/* Window mode with WoW feature 5 also holds USB. */
		if (power.window_mode == 1u && mt7601u_wow_usb_hold())
			USB_CTRL_168C |= 0x40u;
		return 0u;
	}
	case POWER_OP_ADVANCED_STOP:
		power.window_wake = 0u;
		power.advanced_param1 = 0u;
		power.advanced = 0u;
		advanced_sources(0);
		mt7601u_log_printf("stop advanced power-saving\n");
		return 0u;
	default:
		return 0u;
	}
}

void mt7601u_power_set_mode(uint8_t mode)
{
	power.mode = mode;
}

uint8_t mt7601u_power_mode(void)
{
	return power.mode;
}

void mt7601u_power_usb_suspend(void)
{
	power.usb_suspended = 1u;
}

void mt7601u_power_usb_resume(void)
{
	if (power.usb_suspended)
		host_returns++;
	power.usb_suspended = 0u;
}

void mt7601u_power_service(void)
{
	uint32_t psw = irq_save();
	uint32_t request = power.request;
	uint32_t mode = power.request_mode;
	uint32_t time = power.request_time;

	power.request = 0u;
	irq_restore(psw);
	{
		static uint32_t reported;

		if (reported != host_returns) {
			reported = host_returns;
			mt7601u_log_printf("power: host back %u\n", reported);
		}
	}
	if (request) {
		power_sleep(mode, time, 0);
		return;
	}
	/* IMILAB's WIFI task (ILM 0xb6d0) sleeps again on every tick while
	 * USB stays suspended, unless WoW or advanced power saving is on. */
	if (((SYS_REG(0u) >> 16) != 0x7610u ||
	     (SYS_REG(0x104u) & 0x00100000u) != 0u) &&
	    power.usb_suspended && !mt7601u_wow_enabled() && !power.advanced) {
		/* The host's next request also ends the suspend (see usb.c). */
		if (bus_active()) {
			mt7601u_log_printf("power: bus active\n");
			mt7601u_power_usb_resume();
		} else {
			power_sleep(suspend_mode(), 0u, 1);
		}
	}
	/* Woken by the wake timer in window mode: open the next window. */
	if (power.window_wake) {
		power.window_wake = 0u;
		arm_window();
	}
	/* IMILAB 0xb4ac: when the window closes, sleep for the rest of the
	 * period unless the host has been woken. */
	if (power.window_armed &&
	    (int32_t)(power.ticks - power.window_deadline) >= 0) {
		power.window_armed = 0u;
		if (power.advanced && !mt7601u_wow_signalled())
			power_sleep(1u, WINDOW_PERIOD_US - power.window_ms * 1000u, 0);
	}
}

uint32_t mt7601u_power_irq(uint32_t pending)
{
	uint32_t active = pending & SYS_INT_ENABLE;
	uint32_t handled = 0u;

	/* IMILAB 0x6ab4: any interrupt during the sleep sequence rearms the
	 * wake timer for 1 ms and records the wake. */
	if (power.sleeping) {
		SYS_REG(SYS_WAKE_TIMER) = 0x800003E8u;
		power.woke = 1u;
	}
	/* Source 15, IMILAB 0x18f8. */
	if ((active & SOURCE_WAKE) != 0u) {
		uint32_t status = SYS_REG(SYS_WAKE_STATUS);

		power.wake_status |= status;
		if ((status & 1u) != 0u) {
			/* LED 0 follows SYS+0x80 bit 8: steady or off. */
			SYS_REG(0x27Cu) = (SYS_REG(0x80u) & 0x100u) != 0u ?
				0x10000u : 0u;
			SYS_REG(0x280u) = 0u;
			SYS_REG(0x270u) = (SYS_REG(0x270u) & ~0xFFu) | 0x80u;
		}
		if ((status & 0x8000u) != 0u)
			power.usb_suspended = 0u;
		if ((status & 0x1000u) != 0u)
			power.wake_event = 1u;
		if ((status & 0x2000u) != 0u && power.advanced &&
		    power.window_mode == 1u)
			power.window_wake = 1u;
		SYS_REG(SYS_WAKE_STATUS) = status;
		(void)SYS_REG(SYS_WAKE_STATUS);
		handled |= SOURCE_WAKE;
	}
	/* Source 12, IMILAB 0x47a8: count and acknowledge timer 0. */
	if ((active & SOURCE_TICK) != 0u) {
		power.ticks++;
		SYS_REG(SYS_TIMER_STATUS) |= 0x11u;
		SYS_REG(SYS_TIMER_CTRL) |= 0x80u;
		handled |= SOURCE_TICK;
	}
	/* Source 0, IMILAB 0xabb4: PBF bit 17 opens a beacon window. The
	 * whole status word is acknowledged. */
	if ((active & SOURCE_PBF) != 0u) {
		uint32_t status = WLAN_REG(WLAN_PBF_INT_STA);

		if ((status & 0x20000u) != 0u && power.window_mode == 1u) {
			power.window_deadline = power.ticks + power.window_ms;
			power.window_armed = 1u;
		}
		WLAN_REG(WLAN_PBF_INT_STA) = status;
		(void)WLAN_REG(WLAN_PBF_INT_STA);
		handled |= SOURCE_PBF;
	}
	/* Source 1 is enabled only to wake from sleep. The foreground packet
	 * service acknowledges WLAN+0x9e0, so stop it repeating here. */
	if ((active & SOURCE_WLAN) != 0u) {
		SYS_INT_ENABLE &= ~SOURCE_WLAN;
		handled |= SOURCE_WLAN;
	}
	return handled;
}
