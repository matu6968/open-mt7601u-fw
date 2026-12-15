#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>

static uint32_t wlan[0x10000 / 4], ilm[0x10000 / 4], sys[0x2000 / 4];

static volatile uint32_t *test_mmio(uint32_t address)
{
	assert(address < 0x10000u || (address >= 0x410000u && address < 0x420000u) ||
	       (address >= 0x400000u && address < 0x402000u)); /* SYS and USB */
	if (address >= 0x410000u)
		return &wlan[(address - 0x410000u) / 4];
	if (address >= 0x400000u)
		return &sys[(address - 0x400000u) / 4];
	return &ilm[address / 4];
}

#define MMIO32(address) (*test_mmio(address))
#define MMIO8(address) (*(volatile uint8_t *)test_mmio(address))
#define MMIO16(address) (*(volatile uint16_t *)((volatile uint8_t *)test_mmio(address) + ((address) & 2u)))
#define MT7601U_LOG_RING_BASE (0xd000u)

#include "../src/host_regs.c"
#include "../src/fce.c"
#include "../src/led.c"
#include "../src/mailbox.c"
#include "../src/wow.c"
#include "../src/power.c"
#include "../src/crypto.c"
#include "../src/rekey.c"
/* test_mmio has no write-1-to-clear registers, so the start-of-frame flag is
 * a test variable instead. */
#define mt7601u_usb_sof_clear real_usb_sof_clear
#define mt7601u_usb_sof_seen real_usb_sof_seen
#include "../src/usb.c"
#undef mt7601u_usb_sof_clear
#undef mt7601u_usb_sof_seen
#include "mt7601u_usb_desc.h"

/* Not part of the code under test. */
volatile uint32_t mt7601u_trap_code, mt7601u_trap_cause;

void mt7601u_packet_service(struct mt7601u_runtime *runtime, uint32_t events)
{
	(void)runtime;
	(void)events;
}

void mt7601u_packet_receive(struct mt7601u_runtime *runtime)
{
	(void)runtime;
}

static uint32_t calibration, tssi_value;
static int bus_sof, sof_cleared;

void mt7601u_usb_sof_clear(void)
{
	sof_cleared = 1;
}

int mt7601u_usb_sof_seen(void)
{
	assert(sof_cleared);
	sof_cleared = 0;
	return bus_sof;
}

/* Register file behind the RF and BBP stubs while test_register_commands runs. */
static uint8_t bbp_file[256], rf_file[16][64];
static int register_files, register_fault;

enum mt7601u_rf_bbp_status mt7601u_bbp_write(unsigned reg, uint8_t value)
{
	if (register_files) {
		bbp_file[reg] = value;
		return MT7601U_RF_BBP_OK;
	}
	assert(reg == 47 && value == 17);
	return MT7601U_RF_BBP_OK;
}

enum mt7601u_rf_bbp_status mt7601u_bbp_read(unsigned reg, uint8_t *value)
{
	assert(register_files);
	*value = bbp_file[reg];
	return register_fault ? MT7601U_RF_BBP_INVALID : MT7601U_RF_BBP_OK;
}

/* Bank-0 RF accesses come from the advanced power-saving wake path. */
static uint8_t rf0_log[8][2];
static unsigned rf0_writes, rf_ports_held;

enum mt7601u_rf_bbp_status mt7601u_rf_write(unsigned bank, unsigned reg, uint8_t value)
{
	if (register_files) {
		rf_file[bank][reg] = value;
		return MT7601U_RF_BBP_OK;
	}
	if (bank == 0) {
		assert(rf_ports_held && rf0_writes < 8);
		rf0_log[rf0_writes][0] = (uint8_t)reg;
		rf0_log[rf0_writes++][1] = value;
		return MT7601U_RF_BBP_OK;
	}
	assert(bank == 2 && reg == 7 && value == 3);
	return MT7601U_RF_BBP_OK;
}

void mt7601u_rf_bbp_boot_report(void) {}

enum mt7601u_rf_bbp_status mt7601u_rf_read(unsigned bank, unsigned reg, uint8_t *value)
{
	if (register_files) {
		*value = rf_file[bank][reg];
		return MT7601U_RF_BBP_OK;
	}
	assert(rf_ports_held && bank == 0 && reg == 4);
	*value = 0x01u;
	return MT7601U_RF_BBP_OK;
}

enum mt7601u_rf_bbp_status mt7601u_rf_bbp_save_ports(struct mt7601u_rf_bbp_ports *ports)
{
	(void)ports;
	assert(!rf_ports_held);
	rf_ports_held = 1;
	return MT7601U_RF_BBP_OK;
}

enum mt7601u_rf_bbp_status mt7601u_rf_bbp_restore_ports(const struct mt7601u_rf_bbp_ports *ports)
{
	(void)ports;
	assert(rf_ports_held);
	rf_ports_held = 0;
	return MT7601U_RF_BBP_OK;
}

unsigned mt7601u_calibrate(unsigned op)
{
	calibration = op;
	return 0;
}

unsigned mt7601u_iq_calibrate(unsigned op, uint32_t value)
{
	assert(value == 6);
	calibration = op;
	return 0;
}

unsigned mt7601u_bw_calibrate(uint32_t value, unsigned mode)
{
	assert(value == 6 && mode == 1);
	calibration = 6;
	return 0;
}

unsigned mt7601u_dpd_calibrate(uint32_t value)
{
	assert(value == 6);
	calibration = 7;
	return 0;
}

unsigned mt7601u_tssi_kick(uint32_t value)
{
	tssi_value = value;
	return 0;
}

static unsigned unknown_events, ready_events;

static uint32_t unknown_length = 8;

void mt7601u_log_event(enum mt7601u_log_event event, uint32_t first, uint32_t second)
{
	if (event == MT_EVENT_FIRMWARE_READY) {
		assert(first == 1 && second == 1);
		assert(WLAN_COM_REG0 == 1 && WLAN_COM_REG1 == 0x494e4450);
		ready_events++;
		return;
	}
	assert(event == MT_EVENT_UNKNOWN_COMMAND && first <= 127 &&
	       second == unknown_length);
	unknown_events++;
}

static void test_mailbox(struct mt7601u_runtime *runtime)
{
	runtime->stage_mask = MT7601U_STAGE_USB | MT7601U_STAGE_FCE;
	runtime->usb_ep0_reads = 1;
	assert(!mt7601u_mailbox_publish_running(runtime));
	runtime->stage_mask |= MT7601U_STAGE_DMA;
	runtime->usb_ep0_reads = 0;
	assert(!mt7601u_mailbox_publish_running(runtime));
	assert(WLAN_COM_REG0 == 0 && WLAN_COM_REG1 == 0 && ready_events == 0);

	runtime->usb_ep0_reads = 1;
	assert(mt7601u_mailbox_publish_running(runtime));
	assert(runtime->stage_mask & MT7601U_STAGE_ALIVE);
	assert(!mt7601u_mailbox_publish_running(runtime));
	assert(ready_events == 1);
}

static void test_led(struct mt7601u_runtime *runtime)
{
	uint8_t payload[16] = {1};
	const uint32_t patterns[] = {0x10000, 0, 0, 0x32320001, 0x19190001,
				     0x11110001, 0x0a320001};

	SYS_REG(LED_MUX) = 0x12345678;
	for (unsigned mode = 0; mode <= 6; mode++) {
		store_le32(payload + 4, mode);
		assert(run_command_body(runtime, CMD_LED_MODE_OP, payload, 8) == 0);
		if (mode == 2) {
			assert(SYS_REG(LED_MUX) == 0x12348478);
			assert(SYS_REG(LED_ACTIVITY_01) == 0x03070307);
			assert(SYS_REG(LED_ACTIVITY_23) == 0x03070307);
		} else {
			assert(SYS_REG(LED_MUX) == 0x12348278);
			assert(SYS_REG(LED_PATTERN + 8) == patterns[mode]);
			assert(SYS_REG(LED_REPEAT + 8) == 0);
		}
	}
	store_le32(payload + 4, 0x10);
	store_le32(payload + 8, 4);
	assert(run_command_body(runtime, CMD_LED_MODE_OP, payload, 16) == 1);
	assert(SYS_REG(LED_PATTERN + 8) == 0x0a320001);
	store_le32(payload + 8, 3);
	assert(run_command_body(runtime, CMD_LED_MODE_OP, payload, 12) == 1);
	assert(run_command_body(runtime, CMD_LED_MODE_OP, payload, 16) == 0);
	assert(SYS_REG(LED_PATTERN + 8) == 0x11110190);
	assert(SYS_REG(LED_REPEAT + 8) == 0x01000001);
	assert(SYS_REG(LED_PATTERN + 24) == 0x10000);
	assert(SYS_REG(LED_MUX) == 0x82348278);
	store_le32(payload + 4, 7);
	assert(run_command_body(runtime, CMD_LED_MODE_OP, payload, 8) == 1);
	assert(SYS_REG(LED_MUX) == 0x82348278);
}

static void test_wowlan(struct mt7601u_runtime *runtime)
{
	uint8_t feature[8] = {3, 0, 0, 0, 1};
	uint8_t mask[16] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
	uint8_t infra[20] = {3, 0, 0, 0, 2, 1, 2, 3, 4, 5, 2, 6, 7, 8, 9, 10, 1};
	uint8_t frame[26 + 2 + 8 + 102] = {0x88, 0x42};
	uint8_t *magic = frame + 26 + 2 + 8;
	uint32_t rxinfo = RX_PADDING | RX_DECRYPTED;
	uint32_t route = 0x83120005u;

	WLAN_REG(0x80c) = route;
	assert(run_command_body(runtime, CMD_WOW_FEATURE, feature, 8) == 1);
	feature[0] = 1;
	assert(run_command_body(runtime, CMD_WOW_FEATURE, feature, 8) == 0);
	assert(run_command_body(runtime, CMD_WOW_CONFIG, mask, 15) == 1);
	assert(run_command_body(runtime, CMD_WOW_CONFIG, mask, 16) == 0);
	assert(run_command_body(runtime, CMD_WOW_CONFIG, infra, 20) == 0);
	feature[0] = 4;
	assert(run_command_body(runtime, CMD_WOW_FEATURE, feature, 8) == 0);
	feature[0] = 3;
	assert(run_command_body(runtime, CMD_WOW_FEATURE, feature, 8) == 0);
	assert(WLAN_REG(0x80c) == ((route & ~FCE_ROUTE_MASK) | FCE_ROUTE_MCU));
	assert(mt7601u_wow_status() == 0x574f5702u);

	memcpy(frame + 4, infra + 4, 6);
	memcpy(frame + 10, infra + 10, 6);
	memset(magic, 0xff, 6);
	for (unsigned i = 1; i <= 16; i++)
		memcpy(magic + i * 6, infra + 4, 6);
	mt7601u_wow_suspend();
	assert(mt7601u_wow_receive(frame, sizeof(frame) - 2, rxinfo, NULL));
	mt7601u_wow_usb_arm(1);
	assert(mt7601u_wow_receive(frame, sizeof(frame) - 2, rxinfo, NULL));
	assert(!SYS_REG(0x80) && !USB_DMA_CFG);
	mt7601u_wow_suspend();
	assert(mt7601u_wow_receive(frame, sizeof(frame) - 3, rxinfo, NULL));
	assert(mt7601u_wow_receive(frame, sizeof(frame) - 2, RX_PADDING, NULL));
	frame[10] ^= 1;
	assert(mt7601u_wow_receive(frame, sizeof(frame) - 2, rxinfo, NULL));
	assert(!SYS_REG(0x80) && !USB_DMA_CFG);
	frame[10] ^= 1;
	assert(mt7601u_wow_receive(frame, sizeof(frame) - 2, rxinfo, NULL));
	assert(SYS_REG(0x80) == SYS_USB_WAKE_SIGNAL && USB_DMA_CFG == USB_WAKE_ENABLE);
	assert(mt7601u_wow_status() == 0x574f5703u);
	mt7601u_wow_usb_arm(0);
	assert(WLAN_REG(0x80c) == route && !SYS_REG(0x80));
	assert(mt7601u_wow_status() == 0x574f5701u);
	assert(!mt7601u_wow_receive(frame, sizeof(frame) - 2, rxinfo, NULL));
	feature[0] = 1;
	feature[4] = 0;
	assert(run_command_body(runtime, CMD_WOW_FEATURE, feature, 8) == 0);
	assert(mt7601u_wow_status() == 0x574f5700u);
}

static void test_usb_config_speed(void)
{
	/* Interface 0 of the stock config plus BootROM's second interface,
	 * which adds interrupt (0x81) and isochronous (0x83) endpoints that
	 * the ROM leaves at their table values. */
	static const uint8_t config[] = {
		0x09, 0x02, 0x3e, 0x00, 0x02, 0x01, 0x00, 0xa0, 0x50,
		0x09, 0x04, 0x00, 0x00, 0x02, 0xff, 0xff, 0xff, 0x00,
		0x07, 0x05, 0x84, 0x02, 0x00, 0x02, 0x00,
		0x07, 0x05, 0x08, 0x02, 0x00, 0x02, 0x00,
		0x09, 0x04, 0x01, 0x00, 0x03, 0xff, 0xff, 0xff, 0x00,
		0x07, 0x05, 0x81, 0x03, 0x40, 0x00, 0x00,
		0x07, 0x05, 0x82, 0x02, 0x00, 0x02, 0x00,
		0x07, 0x05, 0x83, 0x01, 0x40, 0x00, 0x00,
	};
	const uint32_t n = sizeof(config);
	uint8_t out[sizeof(config)];

	for (uint32_t i = 0; i < n; i++)
		assert(mt7601u_usb_config_byte(config, n, i, 0) == config[i]);
	for (uint32_t i = 0; i < n; i++)
		out[i] = mt7601u_usb_config_byte(config, n, i, 1);
	for (uint32_t i = 0; i < n; i++) {
		/* wMaxPacketSize low bytes of bulk endpoints 0x84, 0x08, 0x82 */
		int low = i == 22 || i == 29 || i == 52;
		int high = i == 23 || i == 30 || i == 53;

		if (low)
			assert(out[i] == 0x40);
		else if (high)
			assert(out[i] == 0x00);
		else
			assert(out[i] == config[i]);
	}
	/* A wLength-truncated request still patches what it sends. */
	assert(mt7601u_usb_config_byte(config, 23, 22, 1) == 0x40);
	assert(mt7601u_usb_config_byte(config, 22, 21, 1) == 0x02);
}

/* The host took the last queued packet: hand its slot back. */
static void drain_response(struct mt7601u_runtime *runtime)
{
	runtime->fce.cmd_resp.desc[runtime->fce.idx_resp][7] |= 0x80u;
	FCE_CMD_CPU_IDX_HOST8 = runtime->fce.idx_resp;
}

static void assert_event(const struct mt7601u_runtime *runtime, unsigned slot,
		uint32_t event, uint32_t sequence, uint32_t word)
{
	assert(load_le32(runtime->fce.cmd_resp.desc[slot] + 12) ==
	       (0x58000000u | (event << 20) | (sequence << 16) | 0x8000u | 8u));
	assert(load_le32(runtime->fce.response_payload[slot]) == word);
	assert(load_le32(runtime->fce.response_payload[slot] + 4) == 0u);
}

static void test_usb_efuse_descriptors(void)
{
	/* Defaults, and eFuse 0x10..0x2f of the sample dump in mt7601u_eeprom. */
	const uint8_t device_default[18] = { 0x12, 0x01, 0x00, 0x02, 0, 0, 0, 0x40,
		0x8f, 0x14, 0x01, 0x76, 0x01, 0x00, 1, 2, 3, 1 };
	const uint8_t config_default[18] = { 9, 2, 0x4a, 0, 1, 1, 0, 0xa0, 0x50,
		9, 4, 0, 0, 8, 0xff, 0xff, 0xff, 0 };
	const uint8_t bos_default[12] = { 5, 0x0f, 0x0c, 0, 1, 7, 0x10, 2, 2, 0, 0, 0 };
	const uint8_t sample[20] = { 0x01, 0x02, 0x8f, 0x14, 0x01, 0x76, 0x00, 0x00,
		0x4a, 0x00, 0x01, 0x00, 0x80, 0x50, 0x08, 0x00, 0x03, 0x00, 0x02, 0x00 };
	/* What BootROM reports for an adapter with these bytes. */
	const uint8_t rom_device[18] = { 0x12, 0x01, 0x01, 0x02, 0, 0, 0, 0x40,
		0x8f, 0x14, 0x01, 0x76, 0x00, 0x00, 1, 2, 3, 1 };
	const uint8_t rom_config[18] = { 9, 2, 0x4a, 0, 1, 1, 0, 0x80, 0x50,
		9, 4, 0, 0, 8, 0xff, 0xff, 0xff, 0 };
	uint8_t eeprom[256] = { 0 }, device[18], config[18], bos[12];

	memcpy(eeprom + 0x10, sample, sizeof(sample));
	memcpy(device, device_default, sizeof(device));
	memcpy(config, config_default, sizeof(config));
	memcpy(bos, bos_default, sizeof(bos));
	mt7601u_usb_apply_efuse(eeprom, device, config, bos);
	assert(!memcmp(device, rom_device, sizeof(device)));
	assert(!memcmp(config, rom_config, sizeof(config)));
	assert(!memcmp(bos, bos_default, sizeof(bos)));

	/* A block-2 read failure leaves the capability descriptor alone. */
	memcpy(bos, bos_default, sizeof(bos));
	mt7601u_usb_apply_efuse(eeprom, device, config, (uint8_t *)0);
	assert(!memcmp(bos, bos_default, sizeof(bos)));

	/* Any other selector, including erased eFuse, keeps every default. */
	for (unsigned selector = 0; selector < 16; selector++) {
		if (selector == 2)
			continue;
		eeprom[0x11] = (uint8_t)selector;
		memcpy(device, device_default, sizeof(device));
		memcpy(config, config_default, sizeof(config));
		mt7601u_usb_apply_efuse(eeprom, device, config, bos);
		assert(!memcmp(device, device_default, sizeof(device)));
		assert(!memcmp(config, config_default, sizeof(config)));
	}
}

static void test_events(struct mt7601u_runtime *runtime)
{
	struct mt7601u_fce_state *state = &runtime->fce;

	memset(state, 0, sizeof(*state));
	runtime->fce.cmd_resp.desc[0][7] = 0xc0u;
	FCE_CMD_CPU_IDX_HOST8 = 0;
	WLAN_REG(0x414) = 0x30080u;
	WLAN_REG(0x438) = 0xffffffffu;
	/* Both reports are off at boot: nothing is sent or acknowledged. */
	send_events(state);
	assert(state->count_responses == 0);

	/* Watermark: high crossing, three copies through a one-slot ring. */
	state->txq_enable = 1;
	state->txq_high = 5;
	state->txq_low = 2;
	WLAN_REG(0x438) = 0x00060000u | 0xff00ffffu;
	send_events(state);
	assert(state->count_responses == 1 && state->txq_left == 2);
	assert_event(runtime, 0, MCU_EVENT_TXQ_WATERMARK, 0, 1);
	drain_response(runtime);
	send_events(state);
	assert_event(runtime, 1, MCU_EVENT_TXQ_WATERMARK, 1, 1);
	drain_response(runtime);
	send_events(state);
	assert_event(runtime, 0, MCU_EVENT_TXQ_WATERMARK, 2, 1);
	assert(state->txq_left == 0);
	/* Still above the mark: no repeat. Between the marks: nothing. */
	drain_response(runtime);
	send_events(state);
	WLAN_REG(0x438) = 0x00040000u;
	send_events(state);
	assert(state->count_responses == 3);
	/* Low crossing. */
	WLAN_REG(0x438) = 0x00020000u;
	send_events(state);
	assert(state->count_responses == 4);
	assert_event(runtime, 1, MCU_EVENT_TXQ_WATERMARK, 0, 0);
	state->txq_enable = 0;
	while (state->txq_left != 0u) {
		drain_response(runtime);
		send_events(state);
	}

	/* PBF_INT_STA: bits 7 and 17 report as 4|1; a busy ring keeps
	 * later bits pending. */
	drain_response(runtime);
	state->pbf_report = 1;
	WLAN_REG(0x414) = 0x20080u;
	send_events(state);
	assert_event(runtime, state->idx_resp ^ 1u, MCU_EVENT_PBF_INT, 0, 5);
	WLAN_REG(0x414) = 0x10000u;
	send_events(state);
	assert(state->pbf_pending == 2);
	WLAN_REG(0x414) = 0;
	drain_response(runtime);
	send_events(state);
	assert(state->pbf_pending == 0);
	assert_event(runtime, state->idx_resp ^ 1u, MCU_EVENT_PBF_INT, 0, 2);
}

static void power_command(uint8_t *payload, uint16_t length, uint32_t op,
		uint32_t value, uint32_t expected)
{
	store_le32(payload, op);
	store_le32(payload + 4, value);
	assert(mt7601u_power_command(payload, length) == expected);
}

static void test_power(void)
{
	uint8_t p[28] = {0};

	/* Fresh state: stock default mode 5, nothing pending. */
	memset(&power, 0, sizeof(power));
	power.mode = 5;

	power_command(p, 7, POWER_OP_SLEEP, 1, 1);
	power_command(p, 8, 0x99u, 1, 0);
	assert(!power.request);

	/* 0x30: the mode is the low byte of word 1, no wake timer. */
	power_command(p, 8, POWER_OP_SLEEP, 0x103u, 0);
	assert(power.request && power.request_mode == 3 && power.request_time == 0);
	power.request = 0;

	SYS_REG(0x80u) = 0x100u;
	power_command(p, 8, POWER_OP_SYS_SETUP, 0, 0);
	assert(SYS_REG(0x80u) == 0x113u);

	/* 0x32: TBTT x 64 - 110000 + (word3 * 1000 - 1000) * word2 - margin. */
	WLAN_REG(0x1124u) = 2000u;
	store_le32(p + 8, 1);
	store_le32(p + 12, 3);
	power_command(p, 16, POWER_OP_SLEEP_TBTT, 2, 0);
	assert(power.request && power.request_mode == 2 &&
	       power.request_time == 128000u - 110000u + 2000u - 200u);
	power.request = 0;
	/* Words 2 and 3 not sent read as zero; mode 5 margin is 5500. */
	power_command(p, 8, POWER_OP_SLEEP_TBTT, 5, 0);
	assert(power.request_time == 128000u - 110000u - 5500u);
	power.request = 0;
	/* Already past: no sleep. */
	WLAN_REG(0x1124u) = 100u;
	power_command(p, 16, POWER_OP_SLEEP_TBTT, 1, 0);
	assert(!power.request);
	power_command(p, 8, POWER_OP_TBTT_CLEAR, 0, 0);

	/* 0x34: window mode 1 clamps the window to 20..60 ms. */
	store_le32(p + 8, 9);
	store_le32(p + 20, 1);
	store_le32(p + 24, 100);
	power_command(p, 28, POWER_OP_ADVANCED, 7, 0);
	assert(power.advanced && power.advanced_param1 == 7 &&
	       power.advanced_param2 == 9 && power.window_mode == 1 &&
	       power.window_ms == 60);
	store_le32(p + 24, 5);
	power_command(p, 28, POWER_OP_ADVANCED, 7, 0);
	assert(power.window_ms == 20);
	store_le32(p + 20, 2);
	power_command(p, 28, POWER_OP_ADVANCED, 7, 0);
	assert(power.window_mode == 0 && power.window_ms == 0);
	/* Advanced power saving blocks the USB-suspend sleep. */
	SYS_REG(0u) = 0x76010000u;
	power.usb_suspended = 1;
	WLAN_REG(0x1004u) = 0;
	mt7601u_power_service();
	assert(WLAN_REG(0x1004u) == 0);
	power_command(p, 8, POWER_OP_ADVANCED_STOP, 0, 0);
	assert(!power.advanced && !power.advanced_param1);

	/* Light sleep (mode 3) restores what it gates. */
	SYS_INT_ENABLE = 0x4u;
	SYS_REG(0x208u) = 0xffffffffu;
	SYS_REG(0xC0u) = 0x13u;
	SYS_REG(0x3Cu) = 0x50000000u;
	SYS_REG(0x418u) = 0x98u;
	SYS_REG(0x88u) = 0x12000000u;
	power.usb_suspended = 0;
	power_command(p, 8, POWER_OP_SLEEP, 3, 0);
	power.request_time = 1500u;
	mt7601u_power_service();
	assert(!power.request && !power.sleeping);
	assert(SYS_INT_ENABLE == 0x4u && SYS_REG(0x208u) == 0xffffffffu &&
	       SYS_REG(0xC0u) == 0x13u && SYS_REG(0x3Cu) == 0 &&
	       SYS_REG(0x418u) == 0x98u && (SYS_REG(0x20u) & 0x1040u) == 0x40u);
	assert(SYS_REG(0x88u) == ((0x12000000u + 1500u) | 0x80000000u));
	assert(WLAN_REG(0x1004u) == 0xCu);

	/* Deep sleep (mode 5) restores the WLAN core registers. */
	WLAN_REG(0x80u) = 0x11u;
	WLAN_REG(0xC0u) = 0x22u;
	WLAN_REG(0x04u) = 0x33u;
	WLAN_REG(0x708u) = 0x44u;
	WLAN_REG(0x20u) = 0x55u;
	WLAN_REG(0x78u) = 0x66u;
	WLAN_REG(0x720u) = 0x77u;
	SYS_REG(0x20u) |= 0x00C00000u; /* Clock-ready bits end the polls. */
	power_command(p, 8, POWER_OP_SLEEP, 5, 0);
	mt7601u_power_service();
	assert(WLAN_REG(0x80u) == 0x11u && WLAN_REG(0xC0u) == 0x22u &&
	       WLAN_REG(0x04u) == 0x33u && WLAN_REG(0x708u) == 0x44u &&
	       WLAN_REG(0x20u) == 0x55u && WLAN_REG(0x78u) == 0x66u &&
	       WLAN_REG(0x720u) == 0x77u && WLAN_REG(0x3Cu) == 0 &&
	       !power.fast_delay);

	/* USB suspend sleeps in mode 5 only while WLAN is disabled. Only light
	 * sleep programs SYS+0x38, and only mode 5 counts clock polls. */
	mt7601u_power_set_mode(5);
	mt7601u_power_usb_suspend();
	WLAN_REG(0x80u) = 0x10u;
	SYS_REG(0x38u) = 0;
	power.xtal_polls = power.pll_polls = 0xffffu;
	mt7601u_power_service();
	assert(SYS_REG(0x38u) == 0 && power.xtal_polls == 0 && power.pll_polls == 0);
	assert(WLAN_REG(0x80u) == 0x10u && power.usb_suspended && !power.sleeping);
	WLAN_REG(0x80u) = 0x11u;
	power.xtal_polls = 0xffffu;
	mt7601u_power_service();
	assert((SYS_REG(0x38u) & 0x1fffu) != 0u && power.xtal_polls == 0xffffu);
	assert(mt7601u_power_mode() == 5);
	/* The host returning ends the suspend, and counts once. */
	{
		uint32_t returns = host_returns;

		mt7601u_power_usb_resume();
		mt7601u_power_usb_resume();
		assert(host_returns == returns + 1u);
	}
	SYS_REG(0x38u) = 0;
	WLAN_REG(0x1004u) = 0;
	mt7601u_power_service();
	assert(SYS_REG(0x38u) == 0 && WLAN_REG(0x1004u) == 0);
	/* So does an active bus, before any sleep. */
	mt7601u_power_usb_suspend();
	bus_sof = 1;
	mt7601u_power_service();
	assert(!power.usb_suspended && SYS_REG(0x38u) == 0 && WLAN_REG(0x1004u) == 0);
	bus_sof = 0;
	/* The host returned after the decision to sleep: no sleep, and the
	 * interrupt enables are as before. A requested sleep still runs. */
	SYS_INT_ENABLE = 0x4u;
	power_sleep(1u, 0u, 1);
	assert(SYS_REG(0x38u) == 0 && WLAN_REG(0x1004u) == 0 &&
	       !power.sleeping && SYS_INT_ENABLE == 0x4u);
	power_sleep(1u, 0u, 0);
	assert(SYS_REG(0x38u) != 0 && WLAN_REG(0x1004u) == 0xCu);

	/* USB suspend sleeps in the FUN_SET 3 mode unless WoW is on; an
	 * unknown mode returns without sleeping but still re-enables MAC. */
	mt7601u_power_set_mode(9);
	mt7601u_power_usb_suspend();
	WLAN_REG(0x1004u) = 0;
	wow.enabled = 1;
	mt7601u_power_service();
	assert(WLAN_REG(0x1004u) == 0);
	wow.enabled = 0;
	mt7601u_power_service();
	assert(WLAN_REG(0x1004u) == 0xCu);
	/* Not this chip revision: no sleep. */
	SYS_REG(0u) = 0x76100000u;
	SYS_REG(0x104u) = 0;
	WLAN_REG(0x1004u) = 0;
	mt7601u_power_service();
	assert(WLAN_REG(0x1004u) == 0);

	/* Source 15 acknowledges SYS+0x25c: USB resume, wake event, LED 0.
	 * Source 1 only masks itself. */
	SYS_INT_ENABLE = 0x8002u;
	SYS_REG(0x25Cu) = 0x9001u;
	SYS_REG(0x80u) = 0x100u;
	SYS_REG(0x270u) = 0x8200u;
	power.sleeping = 1;
	assert(mt7601u_power_irq(0x8006u) == 0x8002u);
	assert(!power.usb_suspended && power.wake_event && power.woke);
	assert(SYS_REG(0x88u) == 0x800003E8u);
	assert(SYS_REG(0x27Cu) == 0x10000u && SYS_REG(0x270u) == 0x8280u);
	assert(SYS_INT_ENABLE == 0x8000u);
	power.sleeping = 0;
	/* Sources not enabled are left alone. */
	SYS_INT_ENABLE = 0x4u;
	assert(mt7601u_power_irq(0x8006u) == 0);
}

/* One USB interrupt with these USB+0x630 events. */
static void usb_interrupt(struct mt7601u_runtime *runtime, uint32_t events)
{
	USB_CMD_630 = events;
	mt7601u_usb_dispatch_interrupt(runtime);
}

static void test_usb_suspend_events(struct mt7601u_runtime *runtime)
{
	memset(&power, 0, sizeof(power));
	usb_interrupt(runtime, 8u);
	assert(power.usb_suspended);
	/* A SETUP ends it, also one reported together with a suspend. */
	usb_interrupt(runtime, 1u);
	assert(!power.usb_suspended);
	usb_interrupt(runtime, 9u);
	assert(!power.usb_suspended);
	/* A bus reset ends it. */
	usb_interrupt(runtime, 8u);
	usb_interrupt(runtime, 0x10u);
	assert(!power.usb_suspended);

	/* WLAN disabled, as Linux leaves it for a suspend: the foreground loop
	 * masks source 2 and must still see the suspend, and no other event. */
	WLAN_REG(0x80u) = 0x10u;
	SYS_INT_ENABLE = 4u;
	SYS_INT_STATUS = 0;
	usb_shutdown_irq_mask = 0;
	runtime->usb_last_setup_signature = usb_setup_signature(usb_setup_byte(0u),
		usb_setup_byte(4u), usb_setup_word(8u), usb_setup_word(16u),
		usb_setup_word(24u));
	runtime->usb_setup_pending = 0;
	USB_CMD_630 = 0x32u;
	mt7601u_usb_irq(runtime);
	assert(!power.usb_suspended && SYS_INT_ENABLE == 0);
	{
		uint32_t events = runtime->usb_suspend_events;

		USB_CMD_630 = 8u;
		mt7601u_usb_irq(runtime);
		assert(power.usb_suspended && runtime->usb_suspend_events == events + 1u);
	}
	/* With WLAN enabled the interrupt owns it. */
	power.usb_suspended = 0;
	WLAN_REG(0x80u) = 0x11u;
	USB_CMD_630 = 8u;
	mt7601u_usb_irq(runtime);
	assert(!power.usb_suspended && SYS_INT_ENABLE == 4u);
	SYS_INT_ENABLE = 0;
	USB_CMD_630 = 0;
}

static const uint8_t test_bssid[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
static const uint8_t test_station[6] = { 0x02, 0xaa, 0xbb, 0xcc, 0xdd, 0xee };

/* Beacon from test_bssid with an SSID IE and a TIM IE whose bitmap control
 * is bmctl and whose single partial-bitmap octet is pvb. */
static unsigned make_beacon(uint8_t *frame, uint8_t bmctl, uint8_t pvb)
{
	unsigned n = 0;

	memset(frame, 0, 64);
	frame[0] = 0x80;
	memcpy(frame + 10, test_bssid, 6);
	memcpy(frame + 16, test_bssid, 6);
	n = 36;
	frame[n++] = 0; frame[n++] = 2; frame[n++] = 'a'; frame[n++] = 'p';
	frame[n++] = 5; frame[n++] = 4;
	frame[n++] = 0;		/* DTIM count */
	frame[n++] = 3;		/* DTIM period */
	frame[n++] = bmctl;
	frame[n++] = pvb;
	return n;
}

/* The null frame in CPU TX slot `slot`: PM bit, sequence, addresses, TXWI
 * and descriptor. */
static void assert_null_frame(struct mt7601u_fce_state *state, unsigned slot,
		unsigned pm, uint8_t seq)
{
	const uint8_t *buffer = state->cpu_tx_payload, *frame = buffer + 20;
	volatile uint8_t *desc = state->cpu_cmd.desc[slot];

	assert(load_le32(desc) == (uint32_t)(uintptr_t)buffer);
	assert((load_le16(desc + 6) & 0x3fffu) == 44u && (desc[7] & 0xc0u) == 0x40u);
	assert((load_le16(desc + 4) & 0x3fffu) == 0 && (desc[5] & 0x40u) == 0);
	assert(load_le32(desc + 12) == (0x04000000u | 0x00080000u | 44u));
	assert(buffer[4] == 0x1c && buffer[5] == 0xff && buffer[6] == 24 &&
	       buffer[7] == 0 && buffer[0] == 0 && buffer[1] == 0);
	assert(frame[0] == 0x48 && frame[1] == (1u | pm << 4));
	assert(!memcmp(frame + 4, test_bssid, 6) && !memcmp(frame + 10, test_station, 6) &&
	       !memcmp(frame + 16, test_bssid, 6));
	assert(frame[22] == (uint8_t)(seq << 4) && frame[23] == (uint8_t)(seq >> 4));
}

static void test_advanced_power(struct mt7601u_runtime *runtime)
{
	struct mt7601u_fce_state *state = &runtime->fce;
	uint8_t p[28] = {0}, frame[64], config[0x54] = {0};
	unsigned length;

	memset(state, 0, sizeof(*state));
	init_free_ring(&state->cpu_cmd);
	memset(&power, 0, sizeof(power));
	power.mode = 5;
	mt7601u_cpu_tx_attach(state);
	memcpy(wow.station, test_station, 6);
	memcpy(wow.bssid, test_bssid, 6);
	wow.enabled = 1;
	wow.routed = 0;
	wow.signalled = 0;

	/* WoW config 2 supplies the AID. */
	store_le32(config, 2);
	config[0x52] = 17;
	assert(mt7601u_wow_command(CMD_WOW_CONFIG, config, sizeof(config)) == 0);
	assert(power.aid == 17);

	/* Window mode: 0x34 starts the tick and the PBF source. */
	SYS_INT_ENABLE = 0x4u;
	SYS_REG(0x418u) = 0x18u;
	store_le32(p + 20, 1);
	store_le32(p + 24, 30);
	power_command(p, 28, POWER_OP_ADVANCED, 1, 0);
	assert(power.tick_on && SYS_INT_ENABLE == 0x1005u && SYS_REG(0x418u) == 0x98u);
	/* Tick and PBF bit 17 arm a 30 ms window and acknowledge. */
	SYS_REG(0x400u) = 0;
	assert(mt7601u_power_irq(0x1000u) == 0x1000u);
	assert(power.ticks == 1 && SYS_REG(0x400u) == 0x11u);
	WLAN_REG(0x414u) = 0x20080u;
	assert(mt7601u_power_irq(0x1u) == 0x1u);
	assert(power.window_armed && power.window_deadline == 31u);
	/* Before the deadline nothing happens. */
	WLAN_REG(0x1004u) = 0;
	power.ticks = 30;
	mt7601u_power_service();
	assert(WLAN_REG(0x1004u) == 0 && power.window_armed);
	/* At the deadline: mode 1 sleep for 95 - 30 ms, then the RF writes. */
	power.ticks = 31;
	SYS_REG(0x88u) = 0;
	rf0_writes = 0;
	mt7601u_power_service();
	assert(!power.window_armed && WLAN_REG(0x1004u) == 0xCu);
	assert(SYS_REG(0x88u) == (65000u | 0x80000000u));
	assert(power.ticks == 31u + 65u);
	assert(SYS_INT_ENABLE == 0x1005u);
	assert(rf0_writes == 3 && !rf_ports_held &&
	       rf0_log[0][0] == 4 && rf0_log[0][1] == 10 &&
	       rf0_log[1][0] == 5 && rf0_log[1][1] == 0x20 &&
	       rf0_log[2][0] == 4 && rf0_log[2][1] == 0x81);
	/* The wake-timer interrupt (SYS+0x25c bit 13) opens the next window. */
	SYS_INT_ENABLE |= 0x8000u;
	SYS_REG(0x25Cu) = 0x2000u;
	mt7601u_power_irq(0x8000u);
	assert(power.window_wake);
	mt7601u_power_service();
	assert(!power.window_wake && power.window_armed &&
	       power.window_deadline == power.ticks + 30u);
	/* A signalled host stops the cycle; host state 0 disarms it. */
	wow.signalled = 1;
	power.ticks = power.window_deadline;
	WLAN_REG(0x1004u) = 0;
	mt7601u_power_service();
	assert(WLAN_REG(0x1004u) == 0);
	wow.signalled = 0;
	power.window_armed = 1;
	mt7601u_power_host_awake();
	assert(!power.window_armed);
	/* Frames are not parsed in window mode. */
	wow.routed = 1;
	length = make_beacon(frame, 0, 0x02);
	mt7601u_power_receive(frame, length, 0);
	assert(state->cpu_tx_queued == 0);

	/* TIM mode: the PBF source goes off, the tick stays. */
	store_le32(p + 20, 0);
	power_command(p, 28, POWER_OP_ADVANCED, 1, 0);
	assert(power.window_mode == 0 && SYS_INT_ENABLE == 0x9004u);

	/* AID 17 with bitmap offset 2: octet 0 bit 1. Our bit set: PM=0. */
	length = make_beacon(frame, 0x02, 0x02);
	mt7601u_power_receive(frame, length, 0);
	assert(power.tim_to_me && !power.tim_bmc && power.tim_dtim_period == 3);
	assert(state->cpu_tx_queued == 1 && FCE_CPU_CMD_IDX8 == 1);
	assert_null_frame(state, 0, 0, 0);
	assert(power.ps_pending == 1 && power.ps_bmc == 0);
	/* Ring busy until the FCE marks the descriptor done. */
	length = make_beacon(frame, 0x02, 0x02);
	mt7601u_power_receive(frame, length, 0);
	assert(state->cpu_tx_queued == 1 && power.null_seq == 2);
	state->cpu_cmd.desc[0][7] |= 0x80u;
	/* A data frame (no BMC announced) sends PM=1. */
	memset(frame, 0, 32);
	frame[0] = 0x08;
	mt7601u_power_receive(frame, 32, 0x10u);
	assert(state->cpu_tx_done == 1 && state->cpu_tx_queued == 2);
	assert(power.ps_pending == 0 && power.ps_sleep == 1);
	assert_null_frame(state, 1, 1, 2);
	/* Not our bit (AID 17 outside offset-0 single octet): no frame. */
	state->cpu_cmd.desc[1][7] |= 0x80u;
	length = make_beacon(frame, 0x00, 0xff);
	mt7601u_power_receive(frame, length, 0);
	assert(!power.tim_to_me && state->cpu_tx_queued == 2);
	/* Errors, short frames, other BSSs and an unrouted host are ignored. */
	length = make_beacon(frame, 0x02, 0x02);
	assert(mt7601u_wow_receive(frame, length, 1u << 9, NULL));
	assert(mt7601u_wow_receive(frame, 20, 0, NULL));
	assert(!power.tim_to_me);
	frame[12] ^= 1;
	mt7601u_power_receive(frame, length, 0);
	assert(!power.tim_to_me);
	frame[12] ^= 1;
	wow.routed = 0;
	mt7601u_power_receive(frame, length, 0);
	assert(power.tim_to_me && state->cpu_tx_queued == 2);

	/* 0x35 stops the tick and both sources. */
	power_command(p, 8, POWER_OP_ADVANCED_STOP, 0, 0);
	assert(!power.tick_on && !power.advanced && SYS_INT_ENABLE == 0x8004u);
	wow.enabled = 0;
}

static void test_wow_keys(void)
{
	uint8_t config[0x54];
	unsigned i;

	wow.enabled = 1;
	wow.routed = 0;
	for (i = 0; i < sizeof(config); i++)
		config[i] = (uint8_t)(0x80u + i);
	store_le32(config, 2);
	store_le32(config + 4, 3);	/* Both flags. */
	config[0x50] = 0x21;
	config[0x51] = 6;		/* AES */
	config[0x52] = 5;
	config[0x53] = 0x23;
	assert(mt7601u_wow_command(CMD_WOW_CONFIG, config, sizeof(config)) == 0);
	assert(!memcmp(keys.ptk, config + 8, 64) && !memcmp(keys.replay, config + 0x48, 8));
	assert(keys.group_index == 0x21 && keys.pairwise_encryption == 6 && keys.group_encryption == 0x23 &&
	       keys.rsn == 1 && keys.version3 == 1 && power.aid == 5);
	/* The TK is PTK bytes 32-47; AES has no MIC keys. */
	assert(!memcmp(keys.slot[0].key, config + 8 + 32, 16));
	assert(keys.slot[0].cipher == 4 && keys.slot[0].length == 16);
	for (i = 0; i < 8; i++)
		assert(keys.slot[0].mic[0][i] == 0 && keys.slot[0].mic[1][i] == 0);

	/* TKIP: MIC keys from PTK bytes 56-63, then 48-55. */
	config[0x51] = 4;
	store_le32(config + 4, 2);
	assert(mt7601u_wow_command(CMD_WOW_CONFIG, config, sizeof(config)) == 0);
	assert(keys.slot[0].cipher == 3 && keys.rsn == 0 && keys.version3 == 1);
	assert(!memcmp(keys.slot[0].mic[0], config + 8 + 56, 8) &&
	       !memcmp(keys.slot[0].mic[1], config + 8 + 48, 8));

	/* Other ciphers store the material but install no pairwise key. */
	config[0x51] = 2;
	assert(mt7601u_wow_command(CMD_WOW_CONFIG, config, sizeof(config)) == 0);
	assert(keys.pairwise_encryption == 2 && keys.slot[0].cipher == 0 &&
	       keys.slot[0].length == 0 && keys.slot[0].key[0] == 0);

	/* A short payload reads the missing bytes as zero. */
	assert(mt7601u_wow_command(CMD_WOW_CONFIG, config, 0x30) == 0);
	assert(keys.ptk[0x27] == config[8 + 0x27] && keys.ptk[0x28] == 0 &&
	       keys.replay[0] == 0 && keys.pairwise_encryption == 0 && power.aid == 0);

	/* A bus reset wipes the material. */
	config[0x51] = 6;
	assert(mt7601u_wow_command(CMD_WOW_CONFIG, config, sizeof(config)) == 0);
	mt7601u_wow_reset();
	for (i = 0; i < sizeof(keys); i++)
		assert(((const uint8_t *)&keys)[i] == 0);
	/* Still gated on WoW being enabled, like the other config types. */
	assert(mt7601u_wow_command(CMD_WOW_CONFIG, config, sizeof(config)) == 1);
}

/* AES-128 encryption and RFC 3394 wrap, test-side, on crypto.c's tables. */
static void test_aes_encrypt(uint8_t *s)
{
	uint8_t t[16];
	unsigned round, i, r, c;

	for (i = 0; i < 16; i++)
		s[i] ^= round_key[i];
	for (round = 1; round <= 10; round++) {
		for (c = 0; c < 4; c++)
			for (r = 0; r < 4; r++)
				t[r + 4 * c] = sbox[s[r + 4 * ((c + r) & 3)]];
		if (round != 10)
			for (c = 0; c < 4; c++) {
				uint8_t a0 = t[4 * c], a1 = t[4 * c + 1], a2 = t[4 * c + 2], a3 = t[4 * c + 3];

				t[4 * c] = gf_mul(a0, 2) ^ gf_mul(a1, 3) ^ a2 ^ a3;
				t[4 * c + 1] = a0 ^ gf_mul(a1, 2) ^ gf_mul(a2, 3) ^ a3;
				t[4 * c + 2] = a0 ^ a1 ^ gf_mul(a2, 2) ^ gf_mul(a3, 3);
				t[4 * c + 3] = gf_mul(a0, 3) ^ a1 ^ a2 ^ gf_mul(a3, 2);
			}
		for (i = 0; i < 16; i++)
			s[i] = t[i] ^ round_key[16 * round + i];
	}
}

static void test_aes_wrap(const uint8_t *kek, const uint8_t *in, unsigned length, uint8_t *out)
{
	unsigned n = length / 8, i, j;
	uint8_t b[16];

	aes_expand(kek);
	memset(out, 0xa6, 8);
	memcpy(out + 8, in, length);
	for (j = 0; j < 6; j++)
		for (i = 1; i <= n; i++) {
			unsigned t = n * j + i;

			memcpy(b, out, 8);
			memcpy(b + 8, out + 8 * i, 8);
			test_aes_encrypt(b);
			memcpy(out, b, 8);
			out[7] ^= (uint8_t)t;
			out[6] ^= (uint8_t)(t >> 8);
			memcpy(out + 8 * i, b + 8, 8);
		}
}

static void test_crypto(void)
{
	static const uint8_t kek[16] = { 0, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15 };
	static const uint8_t plain[16] = { 0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77,
		0x88, 0x99, 0xaa, 0xbb, 0xcc, 0xdd, 0xee, 0xff };
	static const uint8_t wrapped[24] = { 0x1f, 0xa6, 0x8b, 0x0a, 0x81, 0x12, 0xb4, 0x47,
		0xae, 0xf3, 0x4b, 0xd8, 0xfb, 0x5a, 0x7b, 0x82, 0x9d, 0x3e, 0x86, 0x23, 0x71,
		0xd2, 0xcf, 0xe5 };
	static const uint8_t md5[16] = { 0x92, 0x94, 0x72, 0x7a, 0x36, 0x38, 0xbb, 0x1c,
		0x13, 0xf4, 0x8e, 0xf8, 0x15, 0x8b, 0xfc, 0x9d };
	static const uint8_t sha1[20] = { 0x67, 0x5b, 0x0b, 0x3a, 0x1b, 0x4d, 0xdf, 0x4e,
		0x12, 0x48, 0x72, 0xda, 0x6c, 0x2f, 0x63, 0x2b, 0xfe, 0xd9, 0x57, 0xe9 };
	static const uint8_t rc4[9] = { 0xbb, 0xf3, 0x16, 0xe8, 0xd9, 0x40, 0xaf, 0x0a, 0xd3 };
	uint8_t key[16], out[24];

	/* RFC 3394 4.1 both ways; RFC 2202 HMAC-MD5 case 1 and the same input
	 * with HMAC-SHA1 under a 16-byte key; the classic RC4 vector. */
	test_aes_wrap(kek, plain, 16, out);
	assert(!memcmp(out, wrapped, 24));
	assert(mt7601u_aes_unwrap(kek, wrapped, 24, out) == 0 && !memcmp(out, plain, 16));
	assert(mt7601u_aes_unwrap(kek, wrapped, 20, out) != 0);
	memset(key, 0x0b, 16);
	mt7601u_hmac_md5(key, (const uint8_t *)"Hi There", 8, out);
	assert(!memcmp(out, md5, 16));
	mt7601u_hmac_sha1(key, (const uint8_t *)"Hi There", 8, out);
	assert(!memcmp(out, sha1, 20));
	mt7601u_rc4((const uint8_t *)"Key", 3, 0, (const uint8_t *)"Plaintext", out, 9);
	assert(!memcmp(out, rc4, 9));
	mt7601u_crypto_wipe();
	for (unsigned i = 0; i < sizeof(work); i++)
		assert(((uint8_t *)&work)[i] == 0);
}

/* A data frame from the AP carrying an EAPOL-Key group message 1. The
 * hardware has decrypted it, so it holds no IV. Returns the MPDU length. */
static unsigned make_group_msg1(uint8_t *f, int rsn, unsigned info_lo,
		uint8_t replay, const uint8_t *data, unsigned data_length,
		const uint8_t *iv)
{
	uint8_t *e = f + 32, mac[20];
	unsigned body = 95 + data_length;

	memset(f, 0, 32 + 4 + body);
	f[0] = 0x08;
	f[1] = 0x42;
	memcpy(f + 4, test_station, 6);
	memcpy(f + 10, test_bssid, 6);
	memcpy(f + 16, test_bssid, 6);
	f[24] = 0xaa; f[25] = 0xaa; f[26] = 0x03; f[30] = 0x88; f[31] = 0x8e;
	e[0] = 2;
	e[1] = 3;
	e[2] = (uint8_t)(body >> 8);
	e[3] = (uint8_t)body;
	e[4] = rsn ? 2 : 0xfe;
	e[5] = 0x03;
	e[6] = (uint8_t)info_lo;
	e[8] = rsn ? 16 : 32;
	e[16] = replay;
	if (iv)
		memcpy(e + 0x31, iv, 16);
	e[0x61] = (uint8_t)(data_length >> 8);
	e[0x62] = (uint8_t)data_length;
	memcpy(e + 0x63, data, data_length);
	if ((info_lo & 7) == 2) {
		mt7601u_hmac_sha1(keys.ptk, e, 4 + body, mac);
	} else {
		mt7601u_hmac_md5(keys.ptk, e, 4 + body, mac);
	}
	memcpy(e + 0x51, mac, 16);
	return 32 + 4 + body;
}

/* The group message 2 in CPU TX slot 0: header, LLC, EAPOL fields, MIC. */
static void assert_group_msg2(struct mt7601u_fce_state *state, unsigned slot,
		int rsn, unsigned info_lo, unsigned key_length, uint8_t replay)
{
	const uint8_t *buffer = state->cpu_tx_payload, *f = buffer + 20, *e = f + 32;
	uint8_t copy_[99], mac[20];

	assert((load_le16(state->cpu_cmd.desc[slot] + 6) & 0x3fffu) == 152u);
	assert(load_le32(state->cpu_cmd.desc[slot] + 12) == (0x04000000u | 0x00080000u | 152u));
	assert(buffer[3] == 0x40 && buffer[4] == 0x1c && buffer[5] == 1 &&
	       buffer[6] == 131 && buffer[7] == 0);
	assert(f[0] == 0x08 && f[1] == 0x41 && f[2] == 0 && f[22] == 0 && f[23] == 0);
	assert(!memcmp(f + 4, test_bssid, 6) && !memcmp(f + 10, test_station, 6) &&
	       !memcmp(f + 16, test_bssid, 6));
	assert(f[24] == 0xaa && f[25] == 0xaa && f[26] == 3 && f[27] == 0 && f[28] == 0 &&
	       f[29] == 0 && f[30] == 0x88 && f[31] == 0x8e);
	assert(e[0] == 1 && e[1] == 3 && e[2] == 0 && e[3] == 0x5f && e[4] == (rsn ? 2 : 0xfe));
	assert(e[5] == 0x03 && e[6] == info_lo && e[7] == 0 && e[8] == key_length);
	for (unsigned i = 9; i < 16; i++)
		assert(e[i] == 0);
	assert(e[16] == replay && e[0x61] == 0 && e[0x62] == 0);
	memcpy(copy_, e, 99);
	memset(copy_ + 0x51, 0, 16);
	if ((info_lo & 7) == 2)
		mt7601u_hmac_sha1(keys.ptk, copy_, 99, mac);
	else
		mt7601u_hmac_md5(keys.ptk, copy_, 99, mac);
	assert(!memcmp(e + 0x51, mac, 16));
}

static void test_rekey(struct mt7601u_runtime *runtime)
{
	struct mt7601u_fce_state *state = &runtime->fce;
	uint8_t config[0x54], mask[16] = {0}, frame[200], kde[24], data[32], gtk[32], iv[16];
	const uint32_t rxinfo = 0x10u | (1u << 16);
	unsigned length, i;

	test_crypto();
	memset(state, 0, sizeof(*state));
	init_free_ring(&state->cpu_cmd);
	mt7601u_cpu_tx_attach(state);
	memset(&wow, 0, sizeof(wow));
	memcpy(wow.station, test_station, 6);
	memcpy(wow.bssid, test_bssid, 6);
	wow.enabled = 1;
	/* Magic plus wake on PTK renewal and GTK failure; other bits refused. */
	store_le32(mask, 1);
	store_le32(mask + 4, 1);
	store_le32(mask + 8, 0x801);
	assert(mt7601u_wow_command(CMD_WOW_CONFIG, mask, 16) == 1);
	store_le32(mask + 8, 0x601);
	assert(mt7601u_wow_command(CMD_WOW_CONFIG, mask, 16) == 0);
	assert(mt7601u_wow_events() == 0x601);

	/* WPA2/AES: PTK bytes 0x10.., replay 1, group key index 1. */
	for (i = 0; i < sizeof(config); i++)
		config[i] = 0;
	store_le32(config, 2);
	config[4] = 1;
	for (i = 0; i < 64; i++)
		config[8 + i] = (uint8_t)(0x10 + i);
	config[0x48 + 7] = 1;
	config[0x50] = 1;
	config[0x51] = 6;
	config[0x53] = 6;
	assert(mt7601u_wow_command(CMD_WOW_CONFIG, config, sizeof(config)) == 0);
	wow.routed = 1;
	wow.suspended = 1;

	/* GTK KDE for key index 2, wrapped with the KEK. */
	for (i = 0; i < 16; i++)
		gtk[i] = (uint8_t)(0xc0 + i);
	memset(kde, 0, sizeof(kde));
	kde[0] = 0xdd; kde[1] = 22; kde[2] = 0x00; kde[3] = 0x0f; kde[4] = 0xac; kde[5] = 1;
	kde[6] = 2;
	memcpy(kde + 8, gtk, 16);
	test_aes_wrap(keys.ptk + 16, kde, 24, data);
	length = make_group_msg1(frame, 1, 0x82, 2, data, 32, NULL);
	WLAN_REG(0xb000u) = 0x0000f00fu;
	assert(mt7601u_wow_receive(frame, length, rxinfo, NULL));
	assert(!wow.signalled && keys.replay[7] == 2 && keys.group_index == 2);
	for (i = 0; i < 4; i++)
		assert(WLAN_REG(0xac00u + 2 * 32 + 4 * i) == le32(gtk + 4 * i));
	assert(WLAN_REG(0xb000u) == 0x0000f40fu);
	assert(keys.slot[2].cipher == 4 && keys.slot[0].cipher == 4);
	assert(state->cpu_tx_queued == 1 && FCE_CPU_CMD_IDX8 == 1);
	assert_group_msg2(state, 0, 1, 0x02, 0, 2);
	/* Scratch and crypto state are cleared afterwards. */
	for (i = 0; i < sizeof(scratch); i++)
		assert(((uint8_t *)&scratch)[i] == 0);
	for (i = 0; i < sizeof(work); i++)
		assert(((uint8_t *)&work)[i] == 0);

	/* The same counter again: rejected, and the host is woken. */
	length = make_group_msg1(frame, 1, 0x82, 2, data, 32, NULL);
	assert(mt7601u_wow_receive(frame, length, rxinfo, NULL));
	assert(wow.signalled && wow.wake_reason == 0x20000000u && state->cpu_tx_queued == 1);
	wow.signalled = 0;
	/* A corrupted MIC fails the same way. */
	length = make_group_msg1(frame, 1, 0x82, 3, data, 32, NULL);
	frame[32 + 0x51] ^= 1;
	assert(mt7601u_wow_receive(frame, length, rxinfo, NULL));
	assert(wow.signalled && keys.replay[7] == 2);
	wow.signalled = 0;
	/* Protected but not decrypted, or not RFC 1042: ignored, no wake. */
	length = make_group_msg1(frame, 1, 0x82, 3, data, 32, NULL);
	assert(mt7601u_wow_receive(frame, length, 0x10u, NULL));
	frame[29] = 1;
	assert(mt7601u_wow_receive(frame, length, rxinfo, NULL));
	assert(!wow.signalled && keys.replay[7] == 2);
	/* 4-way message 1 (pairwise, ACK, no MIC): wake for PTK renewal. */
	length = make_group_msg1(frame, 1, 0x8a, 3, data, 32, NULL);
	frame[32 + 5] = 0;
	assert(mt7601u_wow_receive(frame, length, rxinfo, NULL));
	assert(wow.signalled && wow.wake_reason == 0x40000000u);
	wow.signalled = 0;

	/* WPA/TKIP: version 1, RC4 key data, GTK index 1 in the key info. */
	state->cpu_cmd.desc[0][7] |= 0x80u;
	config[4] = 0;
	config[0x50] = 3;
	config[0x51] = 4;
	config[0x53] = 4;
	assert(mt7601u_wow_command(CMD_WOW_CONFIG, config, 0x10) == 1); /* routed */
	wow.routed = 0;
	assert(mt7601u_wow_command(CMD_WOW_CONFIG, config, sizeof(config)) == 0);
	wow.routed = 1;
	for (i = 0; i < 32; i++)
		gtk[i] = (uint8_t)(0x40 + i);
	for (i = 0; i < 16; i++)
		iv[i] = (uint8_t)(0x70 + i);
	{
		uint8_t rc4_key[32];

		memcpy(rc4_key, iv, 16);
		memcpy(rc4_key + 16, keys.ptk + 16, 16);
		mt7601u_rc4(rc4_key, 32, 256, gtk, data, 32);
	}
	length = make_group_msg1(frame, 0, 0x91, 2, data, 32, iv);
	assert(mt7601u_wow_receive(frame, length, rxinfo, NULL));
	assert(!wow.signalled && keys.group_index == 1 && keys.slot[1].cipher == 3);
	for (i = 0; i < 4; i++)
		assert(WLAN_REG(0xac00u + 32 + 4 * i) == le32(gtk + 4 * i));
	for (i = 0; i < 2; i++) {
		assert(WLAN_REG(0xac00u + 32 + 16 + 4 * i) == le32(gtk + 24 + 4 * i));
		assert(WLAN_REG(0xac00u + 32 + 24 + 4 * i) == le32(gtk + 16 + 4 * i));
	}
	assert((WLAN_REG(0xb000u) & 0xf0u) == 0x30u);
	/* WPA reports the previous key index (3) and a 32-byte key length. */
	assert(state->cpu_tx_queued == 2);
	assert_group_msg2(state, 1, 0, 0x31, 32, 2);

	/* A bus reset wipes everything. */
	mt7601u_wow_reset();
	for (i = 0; i < sizeof(keys); i++)
		assert(((uint8_t *)&keys)[i] == 0);
	wow.enabled = 0;
	wow.routed = 0;
	wow.suspended = 0;
}

static void test_wow_feature5(void)
{
	uint8_t feature[8] = {0}, p[28] = {0};

	memset(&wow, 0, sizeof(wow));
	memset(&power, 0, sizeof(power));
	power.mode = 5;
	/* Off by default; options 0 and 1 only; no WoW-enable precondition. */
	assert(!mt7601u_wow_usb_hold() && sleep_sources() == 0x8006u);
	store_le32(feature, 5);
	store_le32(feature + 4, 2);
	assert(mt7601u_wow_command(CMD_WOW_FEATURE, feature, 8) == 1);
	store_le32(feature + 4, 1);
	assert(mt7601u_wow_command(CMD_WOW_FEATURE, feature, 8) == 0);
	assert(mt7601u_wow_usb_hold());
	/* The USB source stops being a wake source only with advanced PS. */
	assert(sleep_sources() == 0x8006u);
	USB_CTRL_168C = 0x9u;
	store_le32(p + 20, 0);
	power_command(p, 28, POWER_OP_ADVANCED, 1, 0);
	assert(sleep_sources() == 0x8002u && USB_CTRL_168C == 0x9u);
	/* Window mode also sets USB+0x68c bit 6. */
	store_le32(p + 20, 1);
	store_le32(p + 24, 30);
	power_command(p, 28, POWER_OP_ADVANCED, 1, 0);
	assert(USB_CTRL_168C == 0x49u);
	power_command(p, 8, POWER_OP_ADVANCED_STOP, 0, 0);
	assert(sleep_sources() == 0x8006u);
	/* Cleared by option 0 and by a bus reset. */
	store_le32(feature + 4, 0);
	assert(mt7601u_wow_command(CMD_WOW_FEATURE, feature, 8) == 0);
	assert(!mt7601u_wow_usb_hold());
	store_le32(feature + 4, 1);
	assert(mt7601u_wow_command(CMD_WOW_FEATURE, feature, 8) == 0);
	mt7601u_wow_reset();
	assert(!mt7601u_wow_usb_hold());
	USB_CTRL_168C = 0;
	SYS_INT_ENABLE = 0;
}

/* Run one host command as the FCE ring delivers it and return the length of
 * its reply, the status in *status and the reply bytes in reply. */
static uint32_t command_reply(struct mt7601u_runtime *runtime, uint32_t command,
		uint8_t *payload, uint16_t length, uint32_t *status, uint8_t *reply)
{
	struct mt7601u_fce_state *state = &runtime->fce;
	uint32_t info, sent = state->count_responses;
	uint8_t slot;

	drain_response(runtime);
	slot = state->idx_resp;
	memset(state->response_payload[slot], 0xee, MT7601U_FCE_RESP_BYTES);
	execute_command(runtime, (MT7601U_DMA_COMMAND << MT7601U_TXINFO_TYPE_SHIFT) |
			(command << MT_CMD_TYPE_SHIFT) | 0x50000u | length,
			payload, length);
	assert(state->count_responses == sent + 1u);
	info = load_le32(state->cmd_resp.desc[slot] + 12);
	assert(((info >> 16) & 0xfu) == 5u && (info & FCE_INFO_SELF_GEN) == 0u);
	assert((load_le16(state->cmd_resp.desc[slot] + 6) & 0x3fffu) == (info & 0x3fffu));
	*status = (info >> 20) & 0xfu;
	memcpy(reply, state->response_payload[slot], MT7601U_FCE_RESP_BYTES);
	return info & 0x3fffu;
}

static void test_register_commands(void)
{
	static struct mt7601u_runtime runtime;
	uint8_t p[MT7601U_FCE_TX0_BYTES], out[MT7601U_FCE_RESP_BYTES];
	uint32_t status, i, bad;

	memset(&runtime, 0, sizeof(runtime));
	runtime.fce.cmd_resp.desc[0][7] = 0xc0u;
	runtime.fce.cmd_resp.desc[1][7] = 0xc0u;
	register_files = 1;
	memset(p, 0, sizeof(p));

	/* Writes are acknowledged with 8 bytes, whatever their length. */
	for (i = 0; i < 24; i++) {
		store_le32(p + i * 8, 0x411400u + i * 4);
		store_le32(p + i * 8 + 4, 0x1000u + i);
	}
	for (i = 1; i <= 24; i++) {
		assert(command_reply(&runtime, CMD_RANDOM_WRITE, p, (uint16_t)(i * 8),
				     &status, out) == 8 && status == 0);
		assert(memcmp(out, p, 8) == 0);
	}
	assert(MMIO32(0x411400u + 23 * 4) == 0x1017u);
	store_le32(p, 0x411500u);
	assert(command_reply(&runtime, CMD_BURST_WRITE, p, 192, &status, out) == 8);
	assert(status == 0);
	/* So are commands that fail, and ones nobody knows. */
	assert(command_reply(&runtime, CMD_RANDOM_WRITE, p, 12, &status, out) == 8);
	assert(status == 1);
	unknown_length = 80;
	assert(command_reply(&runtime, CMD_TDLS_CH_SW, p, 80, &status, out) == 8);
	assert(status == 1);
	unknown_length = 8;
	assert(command_reply(&runtime, CMD_RANDOM_WRITE, p, 0, &status, out) == 8);
	assert(status == 1 && load_le32(out) == 0 && load_le32(out + 4) == 0);
	/* FUN_SET's version answer sits inside the acknowledgement. */
	store_le32(p, FIRMWARE_VERSION);
	store_le32(p + 4, 0);
	assert(command_reply(&runtime, CMD_FUN_SET_OP, p, 8, &status, out) == 8);
	assert(status == 0 && load_le32(out) == MT7601U_FW_IDENTITY);

	/* RANDOM_READ: WLAN, SYS, BBP, RF and the log ring in one command. */
	MMIO32(0x411400u) = 0xcafe0001u;
	MMIO32(0x400080u) = 0xcafe0002u;
	MMIO32(MT7601U_LOG_RING_BASE + 8u) = 0xcafe0003u;
	bbp_file[47] = 0xb4u;
	rf_file[5][59] = 0xc5u;
	store_le32(p, 0x411400u);
	store_le32(p + 8, 0x400080u);
	store_le32(p + 16, MT_MCU_BBP_BASE | 47u);
	store_le32(p + 24, MT_MCU_RF_BASE | (5u << 16) | 59u);
	store_le32(p + 32, MT7601U_LOG_RING_BASE + 8u);
	assert(command_reply(&runtime, CMD_RANDOM_READ, p, 40, &status, out) == 40);
	assert(status == 0);
	assert(load_le32(out) == 0x411400u && load_le32(out + 4) == 0xcafe0001u);
	assert(load_le32(out + 12) == 0xcafe0002u && load_le32(out + 20) == 0xb4u);
	assert(load_le32(out + 28) == 0xc5u && load_le32(out + 36) == 0xcafe0003u);
	/* Neither ILM nor anything else outside the register windows. */
	{
		static const uint32_t invalid[] = {
			0u, 0xc000u, 0xcffcu, MT7601U_LOG_RING_END, 0x411402u, 0x420000u, 0x400400u,
			MT_MCU_BBP_BASE | 256u, MT_MCU_RF_BASE | 64u,
			MT_MCU_RF_BASE | (16u << 16), 0xc0000000u,
		};

		for (i = 0; i < sizeof(invalid) / sizeof(invalid[0]); i++) {
			bad = runtime.host_reject_count;
			store_le32(p, invalid[i]);
			assert(command_reply(&runtime, CMD_RANDOM_READ, p, 8, &status, out) == 8);
			assert(status == 1 && runtime.host_reject_count == bad + 1);
			store_le32(p + 4, 1);
			assert(command_reply(&runtime, CMD_BURST_READ, p, 8, &status, out) == 8);
			assert(status == 1);
			store_le32(p + 4, 0);
			assert(command_reply(&runtime, CMD_READ_MODIFY_WRITE, p, 12, &status, out) == 8);
			assert(status == 1);
		}
	}
	/* A serial port that does not answer fails the command. */
	register_fault = 1;
	store_le32(p, MT_MCU_BBP_BASE | 47u);
	assert(command_reply(&runtime, CMD_RANDOM_READ, p, 8, &status, out) == 8);
	assert(status == 1);
	register_fault = 0;

	/* BURST_READ: address, then the words. 47 is the driver's largest. */
	for (i = 0; i < 49; i++)
		MMIO32(0x411600u + i * 4) = 0xd000u + i;
	for (i = 0; i <= 49; i++) {
		store_le32(p, 0x411600u);
		store_le32(p + 4, i);
		assert(command_reply(&runtime, CMD_BURST_READ, p, 8, &status, out) ==
		       (i == 0 ? 8 : (i + 1) * 4));
		assert(status == 0 && load_le32(out) == 0x411600u);
		if (i != 0)
			assert(load_le32(out + 4) == 0xd000u &&
			       load_le32(out + i * 4) == 0xd000u + i - 1);
	}
	for (i = 0; i < 3; i++) {
		static const uint32_t words[] = { 50, 0x7fffffffu, 0xffffffffu };

		store_le32(p, 0x411600u);
		store_le32(p + 4, words[i]);
		assert(command_reply(&runtime, CMD_BURST_READ, p, 8, &status, out) == 8);
		assert(status == 1);
	}
	assert(command_reply(&runtime, CMD_BURST_READ, p, 4, &status, out) == 8);
	assert(status == 1);

	/* READ_MODIFY_WRITE: clear the mask, then set the value. */
	MMIO32(0x411400u) = 0xffff00ffu;
	bbp_file[4] = 0xf1u;
	rf_file[0][4] = 0x81u;
	store_le32(p, 0x411400u);
	store_le32(p + 4, 0x0ff000f0u);
	store_le32(p + 8, 0x01200040u);
	store_le32(p + 12, MT_MCU_BBP_BASE | 4u);
	store_le32(p + 16, 0x18u);
	store_le32(p + 20, 0x08u);
	store_le32(p + 24, MT_MCU_RF_BASE | 4u);
	store_le32(p + 28, 0x80u);
	store_le32(p + 32, 0x02u);
	assert(command_reply(&runtime, CMD_READ_MODIFY_WRITE, p, 36, &status, out) == 8);
	assert(status == 0 && MMIO32(0x411400u) == 0xf12f004fu);
	assert(bbp_file[4] == 0xe9u && rf_file[0][4] == 0x03u);
	assert(command_reply(&runtime, CMD_READ_MODIFY_WRITE, p, 8, &status, out) == 8);
	assert(status == 1);
	assert(command_reply(&runtime, CMD_READ_MODIFY_WRITE, p, 0, &status, out) == 8);
	assert(status == 1);

	/* Key RAM stays out of the diagnostics when a command reads it. */
	MMIO32(0x418000u) = 0x5ec4e700u;
	WLAN_COM_REG3 = 0;
	store_le32(p, 0x418000u);
	assert(command_reply(&runtime, CMD_RANDOM_READ, p, 8, &status, out) == 8);
	assert(status == 0 && WLAN_COM_REG3 == 0 && runtime.host_last_value == 0);

	/* A packet that is no command gets a failed acknowledgement. */
	drain_response(&runtime);
	bad = runtime.fce.count_bad;
	i = runtime.fce.idx_resp;
	execute_command(&runtime, 0x50000u | 80u, p, 80);
	assert(runtime.fce.count_bad == bad + 1);
	assert((load_le32(runtime.fce.cmd_resp.desc[i] + 12) & 0xf03fffu) == 0x100008u);
	register_files = 0;
}

int main(void)
{
	struct mt7601u_runtime runtime = {0};
	uint8_t body[8] = {0};
	uint32_t address, value;

	test_mailbox(&runtime);
	test_led(&runtime);
	test_wowlan(&runtime);
	test_usb_config_speed();
	test_usb_efuse_descriptors();

	store_le32(body, Q_SELECT);
	store_le32(body + 4, 1);
	assert(run_command_body(&runtime, CMD_FUN_SET_OP, body, 8) == 0);
	assert(runtime.fce.qsel == 1);
	/* Stock rule: 4 bytes or more is accepted; value bytes the host did
	 * not send read as zero. */
	assert(run_command_body(&runtime, CMD_FUN_SET_OP, body, 3) == 1);
	assert(run_command_body(&runtime, CMD_FUN_SET_OP, body, 0) == 1);
	assert(run_command_body(&runtime, CMD_FUN_SET_OP, body, 4) == 0);
	assert(runtime.fce.qsel == 0);
	store_le32(body + 4, 0x00000101u);
	assert(run_command_body(&runtime, CMD_FUN_SET_OP, body, 5) == 0);
	assert(runtime.fce.qsel == 1);
	{
		uint8_t long_body[12] = {0};

		store_le32(long_body, Q_SELECT);
		store_le32(long_body + 4, 0);
		store_le32(long_body + 8, 0xffffffffu);
		assert(run_command_body(&runtime, CMD_FUN_SET_OP, long_body, 12) == 0);
		assert(runtime.fce.qsel == 0);
	}
	store_le32(body + 4, 1);
	store_le32(body, ATOMIC_TSSI_SETTING);
	store_le32(body + 4, 0x174u);
	assert(run_command_body(&runtime, CMD_FUN_SET_OP, body, 8) == 0);
	assert(tssi_value == 0x174u);
	store_le32(body, 8);
	store_le32(body + 4, 1);
	assert(run_command_body(&runtime, CMD_FUN_SET_OP, body, 8) == 0);
	store_le32(body, CMD_DEBUG_LEVEL);
	store_le32(body + 4, 2);
	assert(run_command_body(&runtime, CMD_FUN_SET_OP, body, 8) == 0);
	assert(runtime.fce.cmd_debug == 2);
	store_le32(body + 4, 0xf9u); /* Low nibble 9 saturates at 3. */
	assert(run_command_body(&runtime, CMD_FUN_SET_OP, body, 8) == 0);
	assert(runtime.fce.cmd_debug == 3);
	store_le32(body + 4, 0);
	assert(run_command_body(&runtime, CMD_FUN_SET_OP, body, 8) == 0);
	assert(runtime.fce.cmd_debug == 0);
	store_le32(body, FIRMWARE_VERSION);
	store_le32(body + 4, 0x5a5a5a5au);
	assert(run_command_body(&runtime, CMD_FUN_SET_OP, body, 8) == 0);
	assert(load_le32(body) == MT7601U_FW_IDENTITY);
	assert(load_le32(body + 4) == 0x5a5a5a5au);
	/* Unknown functions succeed and change nothing. */
	{
		struct mt7601u_fce_state before = runtime.fce;

		store_le32(body, 0x55u);
		store_le32(body + 4, 1);
		assert(run_command_body(&runtime, CMD_FUN_SET_OP, body, 8) == 0);
		assert(memcmp(&before, &runtime.fce, sizeof(before)) == 0);
		assert(load_le32(body) == 0x55u && load_le32(body + 4) == 1u);
	}
	{
		/* FUN_SET 3 keeps the low nibble: 0 becomes 1, 4 and up 5. */
		static const uint32_t in[] = { 0, 1, 3, 4, 0xf, 0x12 };
		static const uint8_t out[] = { 1, 1, 3, 5, 5, 2 };

		for (unsigned k = 0; k < sizeof(in) / sizeof(in[0]); k++) {
			store_le32(body, POWER_SAVE_MODE);
			store_le32(body + 4, in[k]);
			assert(run_command_body(&runtime, CMD_FUN_SET_OP, body, 8) == 0);
			assert(mt7601u_power_mode() == out[k]);
		}
	}
	store_le32(body, TXQ_WATERMARK);
	store_le32(body + 4, 0x80050002u);
	assert(run_command_body(&runtime, CMD_FUN_SET_OP, body, 8) == 0);
	assert(runtime.fce.txq_enable == 1 && runtime.fce.txq_high == 5 &&
	       runtime.fce.txq_low == 2);
	store_le32(body + 4, 0x00070001u);
	assert(run_command_body(&runtime, CMD_FUN_SET_OP, body, 8) == 0);
	assert(runtime.fce.txq_enable == 0 && runtime.fce.txq_high == 7 &&
	       runtime.fce.txq_low == 1);
	store_le32(body, PBF_INT_REPORT);
	store_le32(body + 4, 3);
	assert(run_command_body(&runtime, CMD_FUN_SET_OP, body, 8) == 0);
	assert(runtime.fce.pbf_report == 1);
	store_le32(body + 4, 0);
	assert(run_command_body(&runtime, CMD_FUN_SET_OP, body, 8) == 0);
	assert(runtime.fce.pbf_report == 0);

	store_le32(body + 4, 6);
	for (unsigned op = 1; op <= 9; op++) {
		store_le32(body, op);
		calibration = 0;
		if (op == 2 || op == 3) {
			assert(run_command_body(&runtime, CMD_CALIBRATION_OP, body, 8) == 1);
			assert(calibration == 0);
		} else {
			assert(run_command_body(&runtime, CMD_CALIBRATION_OP, body, 8) == 0);
			assert(calibration == op);
		}
	}

	for (unsigned op = 0; op < 12; op++)
		assert(run_command_body(&runtime, CMD_WOW_CONFIG, body, 8) == 1);
	for (unsigned op = 0; op < 12; op++)
		assert(run_command_body(&runtime, CMD_WOW_QUERY, body, 8) == 1);
	assert(unknown_events == 8);

	store_le32(body, MT7601U_LOG_RING_BASE);
	MMIO32(MT7601U_LOG_RING_BASE) = 0xa5a5a5a5;
	assert(run_command_body(&runtime, CMD_RANDOM_READ, body, 8) == 0);
	assert(load_le32(body + 4) == 0xa5a5a5a5);
	store_le32(body, MT7601U_LOG_RING_END);
	assert(run_command_body(&runtime, CMD_RANDOM_READ, body, 8) == 1);

	store_le32(body, 0x418000u);
	store_le32(body + 4, 0x12345678u);
	assert(run_command_body(&runtime, CMD_BURST_WRITE, body, 8) == 0);
	assert(MMIO32(0x418000u) == 0x12345678u);
	assert(WLAN_COM_REG3 == 0 && runtime.host_last_value == 0);
	for (address = 0x418000u; address < 0x41b800u; address += 4u) {
		mt7601u_host_access_begin(&runtime, MT7601U_HOST_OP_EP0_WRITE, address + 2u, 2u, 0xbeefu);
		assert(WLAN_COM_REG3 == 0);
		assert(mt7601u_host_write16(&runtime, address + 2u, 0x5a5au));
		assert(MMIO16(address + 2u) == 0x5a5au);
		assert(WLAN_COM_REG3 == 0 && runtime.host_last_value == 0);
		assert(mt7601u_host_read32(&runtime, address, &value));
		assert(value == MMIO32(address));
		assert(WLAN_COM_REG3 == 0);
	}
	mt7601u_host_access_begin(&runtime, MT7601U_HOST_OP_EP0_WRITE, 0x411004u, 2u, 3u);
	assert(mt7601u_host_write16(&runtime, 0x411004u, 3u));
	assert(WLAN_COM_REG3 == 3u);

	memset(&runtime.fce, 0, sizeof(runtime.fce));
	send_command_response(&runtime, 0, 1, body, sizeof(body));
	assert(runtime.fce.count_responses == 0 && runtime.fce.count_bad == 0);
	runtime.fce.cmd_resp.desc[0][7] = 0xc0u;
	FCE_CMD_CPU_IDX_HOST8 = 0;
	send_command_response(&runtime, 0x10000u, 1, body, sizeof(body));
	assert(runtime.fce.count_responses == 1);
	assert((load_le32(runtime.fce.cmd_resp.desc[0] + 12) & 0x00ff0000u) == 0x00110000u);

	test_register_commands();
	test_events(&runtime);
	test_power();
	{
		struct mt7601u_runtime usb_runtime = {0};

		test_usb_suspend_events(&usb_runtime);
	}
	test_advanced_power(&runtime);
	test_wow_keys();
	test_rekey(&runtime);
	test_wow_feature5();
	return 0;
}
