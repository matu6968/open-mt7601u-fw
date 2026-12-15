#include "mt7601u_bw_dpd.h"
#include "mt7601u_runtime.h"
#include "mt7601u_wow.h"
#include "mt7601u_calibration.h"
#include "mt7601u_iq_calibration.h"
#include "mt7601u_rf_bbp.h"
#include "mt7601u_hw.h"
#include "mt7601u_cmd.h"
#include "mt7601u_log_ring.h"
#include "mt7601u_power.h"

/* IMILAB takes up to 63 words. The reply has to fit the command buffer. */
#define BURST_READ_MAX_WORDS	(MT7601U_FCE_TX0_BYTES / 4u - 1u)

static void dma_barrier(void)
{
	__asm__ volatile ("" ::: "memory");
#ifdef __NDS32__
	__builtin_nds32_dsb();
#endif
}

/* FCE descriptors and command payloads are little-endian byte layouts.
 * Convert DMA bytes explicitly, independently of the selected C data ABI;
 * MMIO register accesses retain their native register values. */
static uint32_t load_le32(const volatile uint8_t *p)
{
	return (uint32_t)p[0] | ((uint32_t)p[1] << 8) |
		((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void store_le32(volatile uint8_t *p, uint32_t value)
{
	p[0] = (uint8_t)value;
	p[1] = (uint8_t)(value >> 8);
	p[2] = (uint8_t)(value >> 16);
	p[3] = (uint8_t)(value >> 24);
}

static uint16_t load_le16(const volatile uint8_t *p)
{
	return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static void store_le16(volatile uint8_t *p, uint16_t value)
{
	p[0] = (uint8_t)value;
	p[1] = (uint8_t)(value >> 8);
}

static void clear_bytes(volatile uint8_t *bytes, uint32_t length)
{
	while (length-- != 0u)
		*bytes++ = 0;
}

static void init_free_ring(struct mt7601u_fce_ring *ring)
{
	uint32_t index;

	for (index = 0; index < MT7601U_FCE_RING_ENTRIES; index++) {
		clear_bytes(ring->desc[index], MT7601U_FCE_DESC_BYTES);
		ring->desc[index][7] = 0xC0u;
		ring->info[index] = (void *)0;
	}
}

static void init_buffer_ring(struct mt7601u_fce_ring *ring,
		uint8_t *payload, uint32_t stride, uint16_t buffer_length)
{
	uint32_t index;

	for (index = 0; index < MT7601U_FCE_RING_ENTRIES; index++) {
		clear_bytes(ring->desc[index], MT7601U_FCE_DESC_BYTES);
		ring->info[index] = payload + index * stride;
		store_le32(ring->desc[index],
			(uint32_t)(uintptr_t)ring->info[index]);
		store_le16(ring->desc[index] + 6, buffer_length);
	}
}

static int wait_pdma_idle(void)
{
	uint32_t count = 0x100000u;

	while ((FCE_PDMA_GLOBAL_CONF & MT7601U_FCE_PDMA_BUSY_MASK) != 0u) {
		if (--count == 0u)
			return 0;
	}
	return 1;
}

void mt7601u_fce_init(struct mt7601u_runtime *runtime)
{
	struct mt7601u_fce_state *state = &runtime->fce;
	uint32_t value;

	init_buffer_ring(&state->tx0, &state->tx0_payload[0][0],
		MT7601U_FCE_TX0_BYTES, MT7601U_FCE_TX0_BYTES);
	init_buffer_ring(&state->tx1, &state->tx1_payload[0][0],
		MT7601U_FCE_TX1_BYTES, MT7601U_FCE_TX1_BYTES);
	init_free_ring(&state->cpu_cmd);
	init_free_ring(&state->cmd_resp);
	dma_barrier();
	state->idx_tx0 = 0u;
	state->idx_tx1 = 0u;
	state->idx_cmd = 0u;
	state->idx_resp = 0u;

	/* This follows FUN_3bdc's recovered ordering, with ring storage in the
	 * independent runtime's verified ILM workspace. */
	FCE_PSE_CTRL |= 2u;
	FCE_PDMA_GLOBAL_CONF = 0x40000040u;
	if (!wait_pdma_idle()) {
		runtime->fault = 0xFCE00001u;
		return;
	}

	FCE_TX0_BASE = (uint32_t)(uintptr_t)state->tx0.desc;
	MT7601U_FCE_TX0_MAX = MT7601U_FCE_RING_ENTRIES;
	FCE_TX0_IDX8 = 0u;
	FCE_TX1_BASE = (uint32_t)(uintptr_t)state->tx1.desc;
	MT7601U_FCE_TX1_MAX = MT7601U_FCE_RING_ENTRIES;
	FCE_TX1_IDX8 = 0u;
	FCE_CPU_CMD_BASE = (uint32_t)(uintptr_t)state->cpu_cmd.desc;
	MT7601U_FCE_CPU_CMD_MAX = MT7601U_FCE_RING_ENTRIES;
	FCE_CPU_CMD_IDX8 = 0u;
	FCE_CPU_CMD_CPU_IDX8 = 0u;
	FCE_CMD_BASE = (uint32_t)(uintptr_t)state->cmd_resp.desc;
	MT7601U_FCE_CMD_MAX = MT7601U_FCE_RING_ENTRIES;
	FCE_CMD_CPU_IDX8 = 0u;
	FCE_CMD_CPU_IDX_HOST8 = 0u;

	/* FUN_3bdc: movi r3,1; sbi [0x9a8]; sbi [0x9b8].  Use the literal so the
	 * doorbell does not depend on runtime struct placement. */
	FCE_TX0_IDX8 = 1u;
	FCE_TX1_IDX8 = 1u;

	/* FUN_3bdc's low-byte patch is confirmed by the native post-init
	 * readback 0x40000045. Descriptor byte conversion is separate. */
	value = FCE_PDMA_GLOBAL_CONF;
	FCE_PDMA_GLOBAL_CONF = value | 5u;
	state->count_a8 = FCE_PDMA_GLOBAL_CONF;
	mt7601u_cpu_tx_attach(state);
	runtime->stage_mask |= MT7601U_STAGE_FCE;
}

static int response_ring_available(struct mt7601u_fce_state *state)
{
	uint8_t host = FCE_CMD_CPU_IDX_HOST8 & 1u;
	uint8_t next = (uint8_t)((state->idx_resp + 1u) & 1u);

	return next != host && (state->cmd_resp.desc[state->idx_resp][7] & 0x80u);
}

static void copy_bytes(uint8_t *dst, const uint8_t *src, uint32_t length)
{
	while (length-- != 0u)
		*dst++ = *src++;
}

/* RX FCE info bit 15: the MCU generated this packet on its own. */
#define FCE_INFO_SELF_GEN	(1u << 15)

/* Queue one MCU-to-host packet on the command-response ring. info carries
 * the sequence, event type, and SELF_GEN bits. Returns 0 once queued. */
static int queue_response(struct mt7601u_fce_state *state, uint32_t info,
		const uint8_t *payload, uint16_t payload_length)
{
	uint8_t index;
	volatile uint8_t *desc;
	uint32_t response;
	uint16_t response_length = payload_length;
	uint32_t copy_length;
	uint32_t i;

	if (!response_ring_available(state))
		return 1;

	if (response_length < 8u)
		response_length = 8u;
	if (response_length > MT7601U_FCE_RESP_BYTES - 8u)
		return 1;

	index = state->idx_resp;
	desc = state->cmd_resp.desc[index];
	response = (uint32_t)response_length | info | 0x58000000u |
		((uint32_t)(state->qsel & 3u) << 25);
	copy_length = payload_length;
	if (copy_length > response_length)
		copy_length = response_length;
	if (payload != (const uint8_t *)0)
		copy_bytes(state->response_payload[index], payload, copy_length);
	for (i = copy_length; i < response_length; i++)
		state->response_payload[index][i] = 0u;
	store_le32(desc, (uint32_t)(uintptr_t)state->response_payload[index]);
	store_le16(desc + 6, (uint16_t)((load_le16(desc + 6) & 0xc000u) |
			(response_length & 0x3fffu)));
	desc[7] = (uint8_t)((desc[7] & 0x3fu) | 0x40u);
	desc[5] &= 0x7fu;
	store_le32(desc + 12, response);
	dma_barrier();

	state->idx_resp = (uint8_t)((index + 1u) & 1u);
	FCE_CMD_CPU_IDX8 = state->idx_resp;
	state->count_responses++;
	return 0;
}

static void send_command_response(struct mt7601u_runtime *runtime,
		uint32_t txinfo, uint32_t status, const uint8_t *payload,
		uint16_t payload_length)
{
	struct mt7601u_fce_state *state = &runtime->fce;

	if (((txinfo >> 16) & 0xfu) == 0u)
		return;
	if (queue_response(state, (txinfo & 0x000f0000u) |
			((status & 0xfu) << 20), payload, payload_length))
		state->count_bad++;
}

static int send_event(struct mt7601u_fce_state *state, uint32_t event,
		uint32_t sequence, uint32_t word)
{
	uint8_t payload[8];

	/* Explicit stores: an initializer may become a libc memset call. */
	store_le32(payload, word);
	store_le32(payload + 4, 0u);
	return queue_response(state, FCE_INFO_SELF_GEN |
			((sequence & 0xfu) << 16) | ((event & 0xfu) << 20),
			payload, sizeof(payload));
}

#define PBF_INT_STA	0x0414u
#define TXRXQ_PCNT	0x0438u
#define TXQ_EVENT_COPIES	3u

/* IMILAB's WIFI task (ILM 0xb6d0) runs these checks every tick. Its
 * response pool lets it fire all copies at once and drop any that find no
 * buffer. This ring holds one packet in flight, so unsent copies and
 * acknowledged bits stay pending and go out on later passes instead. */
static void send_events(struct mt7601u_fce_state *state)
{
	/* PBF_INT_STA report (IMILAB ILM 0x1d50): acknowledge each set bit
	 * with the same read-modify-write and report them together. */
	if (state->pbf_report != 0u) {
		uint32_t status = WLAN_REG(PBF_INT_STA);

		if ((status & 0x80u) != 0u) {
			WLAN_REG(PBF_INT_STA) |= 0x80u;
			state->pbf_pending |= 4u;
		}
		if ((status & 0x10000u) != 0u) {
			WLAN_REG(PBF_INT_STA) |= 0x10000u;
			state->pbf_pending |= 2u;
		}
		if ((status & 0x20000u) != 0u) {
			WLAN_REG(PBF_INT_STA) |= 0x20000u;
			state->pbf_pending |= 1u;
		}
	}
	if (state->pbf_pending != 0u &&
	    send_event(state, MCU_EVENT_PBF_INT, 0u, state->pbf_pending) == 0)
		state->pbf_pending = 0u;

	/* TX queue 2 watermarks with hysteresis (IMILAB ILM 0x1c24). Each
	 * crossing is reported three times, with sequences 0, 1 and 2. */
	if (state->txq_enable != 0u) {
		uint32_t pages = (WLAN_REG(TXRXQ_PCNT) >> 16) & 0xffu;

		if (pages >= state->txq_high && !state->txq_high_sent) {
			state->txq_low_sent = 0u;
			state->txq_high_sent = 1u;
			state->txq_event = 1u;
			state->txq_left = TXQ_EVENT_COPIES;
		}
		if (pages <= state->txq_low && !state->txq_low_sent) {
			state->txq_high_sent = 0u;
			state->txq_low_sent = 1u;
			state->txq_event = 0u;
			state->txq_left = TXQ_EVENT_COPIES;
		}
	}
	while (state->txq_left != 0u &&
	       send_event(state, MCU_EVENT_TXQ_WATERMARK,
			  TXQ_EVENT_COPIES - state->txq_left,
			  state->txq_event) == 0)
		state->txq_left--;
}

static struct mt7601u_fce_state *cpu_tx_state;

void mt7601u_cpu_tx_attach(struct mt7601u_fce_state *state)
{
	cpu_tx_state = state;
}

/* IMILAB 0x2838/0x28bc with their TXWI (0x2648/0x25c4), CPU ring submit
 * (0x3f14) and reclaim (0x4150). One frame in flight, as IMILAB requires;
 * always one segment (IMILAB's two-segment TXINFO length adds a pointer). */
int mt7601u_cpu_tx(const uint8_t *frame, uint32_t length, uint8_t wcid,
		uint8_t txwi_phy)
{
	struct mt7601u_fce_state *state = cpu_tx_state;
	uint8_t *buffer;
	uint32_t pad = ((length + 3u) & ~3u) - length;
	uint32_t total = 20u + length + pad;
	uint8_t slot;
	volatile uint8_t *desc;
	uint32_t i;

	if (state == (struct mt7601u_fce_state *)0)
		return 1;
	buffer = state->cpu_tx_payload;
	slot = state->idx_cmd & 1u;
	while (state->cpu_tx_queued != state->cpu_tx_done &&
	       (state->cpu_cmd.desc[state->cpu_tx_done & 1u][7] & 0x80u) != 0u) {
		state->cpu_cmd.desc[state->cpu_tx_done & 1u][7] |= 0xC0u;
		state->cpu_cmd.desc[state->cpu_tx_done & 1u][5] |= 0x40u;
		state->cpu_tx_done++;
	}
	desc = state->cpu_cmd.desc[slot];
	if (state->cpu_tx_queued != state->cpu_tx_done ||
	    total > MT7601U_FCE_CPU_TX_BYTES || (desc[7] & 0x80u) == 0u)
		return 1;

	/* TXWI: MCS 0 in the requested PHY mode, no ACK request, BA window
	 * 7, and the WCID whose key the MAC uses for a protected frame. */
	for (i = 0u; i < 20u; i++)
		buffer[i] = 0u;
	buffer[3] = txwi_phy;
	buffer[4] = 0x1Cu;
	buffer[5] = wcid;
	buffer[6] = (uint8_t)length;
	buffer[7] = (uint8_t)((length >> 8) & 0xFu);
	for (i = 0u; i < length; i++)
		buffer[20u + i] = frame[i];
	for (; i < length + pad; i++)
		buffer[20u + i] = 0u;
	dma_barrier();

	store_le32(desc, (uint32_t)(uintptr_t)buffer);
	store_le16(desc + 6, (uint16_t)((load_le16(desc + 6) & 0xC000u) | total));
	desc[7] |= 0x40u;
	store_le32(desc + 8, 0u);
	store_le16(desc + 4, (uint16_t)(load_le16(desc + 4) & 0xC000u));
	desc[7] &= 0x7Fu;
	desc[5] &= 0xBFu;
	/* TXINFO: length, 802.11 frame (bit 19), QSEL 2 (EDCA). */
	desc[15] = 4u;
	desc[14] = (uint8_t)((desc[14] & 0xCFu) | 8u);
	store_le16(desc + 12, (uint16_t)total);
	dma_barrier();

	state->idx_cmd = (uint8_t)((slot + 1u) & 1u);
	FCE_CPU_CMD_IDX8 = state->idx_cmd;
	state->cpu_tx_queued++;
	return 0;
}

/* Register commands reach what EP0 reaches, BBP and RF registers through
 * their serial ports, and the log ring. */
static int command_read32(struct mt7601u_runtime *runtime, uint32_t address,
		uint32_t *value)
{
	if ((address & 3u) == 0u && address >= MT7601U_LOG_RING_BASE &&
			address <= MT7601U_LOG_RING_END - 4u) {
		*value = MMIO32(address);
		return 1;
	}
	mt7601u_host_access_begin(runtime, MT7601U_HOST_OP_FCE_READ,
			address, 4u, 0u);
	return mt7601u_host_read32(runtime, address, value);
}

__attribute__((noinline))
static uint32_t run_command_body(struct mt7601u_runtime *runtime,
		uint32_t command, uint8_t *payload, uint16_t length)
{
	struct mt7601u_fce_state *state = &runtime->fce;
	uint32_t i;

	if (command == CMD_FUN_SET_OP) {
		uint32_t operation;
		uint32_t value;

		/* IMILAB accepts any length from 4 up, then reads the value
		 * word regardless. Take only the value bytes actually sent;
		 * the rest read as zero instead of a previous command's. */
		if (length < 4u)
			return 1u;
		operation = load_le32(payload);
		value = 0u;
		for (i = 4u; i < length && i < 8u; i++)
			value |= (uint32_t)payload[i] << ((i - 4u) * 8u);
		if (operation == Q_SELECT) {
			state->qsel = (uint8_t)value;
			if (state->qsel >= 2u)
				state->qsel = 0;
		} else if (operation == POWER_SAVE_MODE) {
			/* IMILAB stores 0 as 1 and anything from 4 up as 5. */
			value &= 0xfu;
			mt7601u_power_set_mode((uint8_t)(value == 0u ? 1u :
					value < 4u ? value : 5u));
		} else if (operation == TXQ_WATERMARK) {
			state->txq_high = (uint8_t)(value >> 16);
			state->txq_low = (uint8_t)value;
			state->txq_enable = (uint8_t)(value >> 31);
		} else if (operation == PBF_INT_REPORT) {
			state->pbf_report = (uint8_t)(value & 1u);
		} else if (operation == CMD_DEBUG_LEVEL) {
			/* IMILAB cmd_fun_set_op (ILM 0x223c) keeps the low
			 * nibble and saturates it at 3. */
			value &= 0xfu;
			state->cmd_debug = (uint8_t)(value < 4u ? value : 3u);
		} else if (operation == FIRMWARE_VERSION) {
			/* IMILAB returns its release ID here, in the payload
			 * the response echoes. Report this image's identity,
			 * which the verbose banner also prints. */
			store_le32(payload, MT7601U_FW_IDENTITY);
		} else if (operation == ATOMIC_TSSI_SETTING) {
			return mt7601u_tssi_kick(value) ? 1u : 0u;
		} else if (operation == 8u) {
			state->bw_filter_mode = (uint8_t)value & 1u;
		}
		/* IMILAB cmd_fun_set_op reports success for any other
		 * function, with no effect. */
		return 0u;
	}

	if (command == CMD_BURST_WRITE) {
		uint32_t address;

		if (length < 8u || (length & 3u) != 0u)
			return 1u;
		address = load_le32(payload);
		for (i = 1u; i < (uint32_t)length / 4u; i++, address += 4u) {
			uint32_t value = load_le32(payload + i * 4u);

			mt7601u_host_access_begin(runtime,
				MT7601U_HOST_OP_FCE_WRITE, address, 4u, value);
			if (!mt7601u_host_write32(runtime, address, value))
				return 1u;
		}
		return 0u;
	}

	if (command == CMD_RANDOM_WRITE) {
		if (length == 0u || (length & 7u) != 0u)
			return 1u;
		for (i = 0u; i < (uint32_t)length / 4u; i += 2u) {
			uint32_t address = load_le32(payload + i * 4u);
			uint32_t value = load_le32(payload + (i + 1u) * 4u);

			mt7601u_host_access_begin(runtime,
				MT7601U_HOST_OP_FCE_WRITE, address, 4u, value);
			if (!mt7601u_host_write32(runtime, address, value))
				return 1u;
		}
		return 0u;
	}

	if (command == CMD_RANDOM_READ) {
		if (length == 0u || (length & 7u) != 0u || length > 192u)
			return 1u;
		for (i = 0u; i < (uint32_t)length / 4u; i += 2u) {
			uint32_t value;

			if (!command_read32(runtime, load_le32(payload + i * 4u),
					&value))
				return 1u;
			store_le32(payload + (i + 1u) * 4u, value);
		}
		return 0u;
	}

	if (command == CMD_BURST_READ) {
		uint32_t address, count;

		/* The reply is the address word, then count data words, in the
		 * command's own buffer (IMILAB cmd_burst_read, ILM 0x19c4). */
		if (length < 8u)
			return 1u;
		address = load_le32(payload);
		count = load_le32(payload + 4u);
		if (count > BURST_READ_MAX_WORDS)
			return 1u;
		for (i = 1u; i <= count; i++, address += 4u) {
			uint32_t value;

			if (!command_read32(runtime, address, &value))
				return 1u;
			store_le32(payload + i * 4u, value);
		}
		return 0u;
	}

	if (command == CMD_READ_MODIFY_WRITE) {
		/* Address, bits to clear, bits to set (IMILAB
		 * cmd_read_modify_write, ILM 0x2148). */
		if (length == 0u || length % 12u != 0u)
			return 1u;
		for (i = 0u; i < (uint32_t)length; i += 12u) {
			uint32_t address = load_le32(payload + i);
			uint32_t value;

			mt7601u_host_access_begin(runtime,
				MT7601U_HOST_OP_FCE_READ, address, 4u, 0u);
			if (!mt7601u_host_read32(runtime, address, &value))
				return 1u;
			value = (value & ~load_le32(payload + i + 4u)) |
				load_le32(payload + i + 8u);
			mt7601u_host_access_begin(runtime,
				MT7601U_HOST_OP_FCE_WRITE, address, 4u, value);
			if (!mt7601u_host_write32(runtime, address, value))
				return 1u;
		}
		return 0u;
	}

	if (command == CMD_CALIBRATION_OP) {
		uint32_t operation, value;

		if (length != 8u)
			return 1u;
		operation = load_le32(payload);
		value = load_le32(payload + 4);
		/* Linux has released reset and installed PHY tables before its first
		 * calibration. Report real shared reads once at that boundary. */
		mt7601u_rf_bbp_boot_report();
		if (operation == 1u || operation == 9u)
			return mt7601u_calibrate(operation) ? 1u : 0u;
		if (operation == 6u)
			return mt7601u_bw_calibrate(value, state->bw_filter_mode) ? 1u : 0u;
		if (operation == 7u)
			return mt7601u_dpd_calibrate(value) ? 1u : 0u;
		if (operation == 4u || operation == 5u || operation == 8u)
			return mt7601u_iq_calibrate(operation, value) ? 1u : 0u;
		return 1u;
	}
	if (command == CMD_LED_MODE_OP) {
		if (length != 8u && length != 16u)
			return 1u;
		for (i = 0; i < length; i += 8u) {
			/* IMILAB cmd_led_mode (ILM 0x16b4) logs each entry
			 * before deciding whether it applies. */
			mt7601u_log_printf("LedNo:%d, LedCtrl:%d \n",
					   load_le32(payload + i),
					   load_le32(payload + i + 4u));
			if (!mt7601u_led_mode_valid(load_le32(payload + i),
						    load_le32(payload + i + 4u)))
				return 1u;
		}
		for (i = 0; i < length; i += 8u)
			mt7601u_led_set_mode(load_le32(payload + i),
					    load_le32(payload + i + 4u));
		return 0u;
	}
	if (command == CMD_WOW_CONFIG || command == CMD_WOW_FEATURE)
		return mt7601u_wow_command(command, payload, length);
	if (command == CMD_POWER_SAVING_OP)
		return mt7601u_power_command(payload, length);
	/* Bound repeated input-dependent output. Log only metadata. */
	if (state->unknown_reports < 8u) {
		state->unknown_reports++;
		mt7601u_log_event(MT_EVENT_UNKNOWN_COMMAND, command, length);
	}
	return 1u;
}

__attribute__((section(".portguard"), noinline))
static uint32_t run_command(struct mt7601u_runtime *runtime,
		uint32_t command, uint8_t *payload, uint16_t length)
{
	struct mt7601u_rf_bbp_ports ports;
	uint32_t status;
	int borrowed = (command == CMD_CALIBRATION_OP && length == 8u) ||
		(command == CMD_FUN_SET_OP && length >= 4u &&
		 load_le32(payload) == ATOMIC_TSSI_SETTING);
	/* EP0 and FCE execute under the foreground GIE exclusion. A Linux
	 * direct CSR read or halfword pair can straddle this command boundary;
	 * restore its real completed controller word after calibration. */
	if (borrowed && mt7601u_rf_bbp_save_ports(&ports)) {
		mt7601u_log_printf("ports: save failed cmd=%u\n", command);
		return 1u;
	}
	status = run_command_body(runtime, command, payload, length);
	if (borrowed && mt7601u_rf_bbp_restore_ports(&ports)) {
		mt7601u_log_printf("ports: restore failed cmd=%u\n", command);
		return 1u;
	}
	return status;
}

/* IMILAB cmd_dispatch (ILM 0x2348) answers every command with an 8-byte
 * acknowledgement, the head of the command's own buffer, except the two that
 * return data. MediaTek's vendor driver checks for that length. */
#define COMMAND_ACK_BYTES	8u

static void execute_command(struct mt7601u_runtime *runtime, uint32_t txinfo,
		uint8_t *payload, uint16_t length)
{
	struct mt7601u_fce_state *state = &runtime->fce;
	uint16_t reply = length < COMMAND_ACK_BYTES ? length : COMMAND_ACK_BYTES;
	uint32_t burst_words;
	uint32_t status;
	uint8_t command;

	if ((txinfo & MT7601U_TXINFO_TYPE_MASK) !=
			(MT7601U_DMA_COMMAND << MT7601U_TXINFO_TYPE_SHIFT)) {
		state->count_bad++;
		status = 1u;
	} else {
		command = mt7601u_txinfo_command_id(txinfo);
		/* IMILAB cmd_dispatch (ILM 0x2348) traces every command while
		 * FUN_SET CMD_DEBUG_LEVEL is nonzero. */
		if (state->cmd_debug != 0u) {
			mt7601u_log_printf("CmdInfo.Reg = %x, Length =%d \n",
					   txinfo, length);
			mt7601u_log_printf("CmdInfo.Field.Cmd_Type = %d\n",
					   command);
		}
		/* The first data word replaces the word count. */
		burst_words = load_le32(payload + 4u);
		status = run_command(runtime, command, payload, length);
		if (command == CMD_RANDOM_READ)
			reply = length;
		else if (command == CMD_BURST_READ && status == 0u)
			reply = (uint16_t)((burst_words + 1u) * 4u);
	}
	send_command_response(runtime, txinfo, status, payload, reply);
}

static void service_command(struct mt7601u_runtime *runtime,
		uint8_t index, volatile uint8_t *desc)
{
	struct mt7601u_fce_state *state = &runtime->fce;
	uint32_t pointer = load_le32(desc);
	uint32_t txinfo;
	uint16_t length;

	length = load_le16(desc + 6);
	length &= 0x3fffu;
	if (length > MT7601U_FCE_TX0_BYTES) {
		state->count_bad++;
		return;
	}
	if (pointer != (uint32_t)(uintptr_t)state->tx0_payload[index]) {
		state->count_bad++;
		return;
	}
	txinfo = load_le32(desc + 12);
	state->last_txinfo = txinfo;
	execute_command(runtime, txinfo, state->tx0_payload[index], length);
	state->count_commands++;
}

void mt7601u_fce_service(struct mt7601u_runtime *runtime)
{
	struct mt7601u_fce_state *state = &runtime->fce;
	uint8_t producer = FCE_TX0_CPU_IDX8 & 1u;
	uint8_t consumer = state->idx_tx0 & 1u;
	volatile uint8_t *desc;

	while (consumer != producer) {
		desc = state->tx0.desc[consumer];
		if ((desc[7] & 0x80u) == 0u)
			break;
		dma_barrier();
		service_command(runtime, consumer, desc);
		clear_bytes(desc, MT7601U_FCE_DESC_BYTES);
		store_le32(desc, (uint32_t)(uintptr_t)state->tx0_payload[consumer]);
		store_le16(desc + 6, MT7601U_FCE_TX0_BYTES);
		dma_barrier();
		/* Stock FUN_42bc returns this consumed slot to the FCE with its
		 * index, then advances its private consumer cursor. */
		FCE_TX0_IDX8 = consumer;
		consumer = (uint8_t)((consumer + 1u) & 1u);
		state->idx_tx0 = consumer;
		producer = FCE_TX0_CPU_IDX8 & 1u;
	}
	/* After the commands, so their responses get the ring first. */
	send_events(state);
	mt7601u_packet_receive(runtime);
}
