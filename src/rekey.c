#include "mt7601u_runtime.h"
#include "mt7601u_rekey.h"
#include "mt7601u_crypto.h"
#include "mt7601u_power.h"
#include "mt7601u_wow.h"

/* In-firmware WPA/RSN group rekey while the host sleeps, after IMILAB's
 * WoW data path (ILM 0x3668), EAPOL-Key dispatch (0x0ff4, 0x0eac), MIC
 * check and key-data decryption (0x0c5c), GTK extraction (0x0878), shared
 * key install (0x06e0, 0x0558), group message 2 (0x0a74, 0x09a0) and its
 * transmission (0x28bc).
 *
 * Differences from IMILAB, all bounds that IMILAB does not check: frames
 * shorter than the fields they claim are ignored, GTKs longer than 32 bytes
 * are refused, and an RSN group message 1 without a GTK KDE fails (IMILAB
 * would reinstall its previous GTK at key index 0). Key data is decrypted
 * with this image's own MD5, SHA-1, AES and RC4 rather than boot-ROM
 * routines, and all key material stays outside host-readable memory. */

/* Host encryption types (Ndis802_11Encryption*) and hardware cipher codes. */
#define ENCRYPTION_TKIP		4u
#define ENCRYPTION_AES		6u
#define ENCRYPTION_WEP		11u
#define CIPHER_WEP104		2u
#define CIPHER_TKIP		3u
#define CIPHER_AES		4u

#define PTK_BYTES		64u
#define KCK_OFFSET		0u
#define KEK_OFFSET		16u
#define PTK_TK_OFFSET		32u
#define PTK_MIC_OFFSET		48u
#define REPLAY_BYTES		8u
#define GTK_MAX_BYTES		32u

/* EAPOL-Key frame offsets, from the EAPOL header. */
#define EAPOL_LENGTH		2u
#define EAPOL_DESCRIPTOR	4u
#define EAPOL_INFO_HI		5u
#define EAPOL_INFO_LO		6u
#define EAPOL_KEY_LENGTH	7u
#define EAPOL_REPLAY		9u
#define EAPOL_IV		0x31u
#define EAPOL_MIC		0x51u
#define EAPOL_DATA_LENGTH	0x61u
#define EAPOL_DATA		0x63u
#define EAPOL_MSG2_BODY		0x5fu

#define INFO_HI_MIC		0x01u
#define INFO_HI_SECURE		0x02u
#define INFO_LO_PAIRWISE	0x08u
#define INFO_LO_ACK		0x80u

/* WoW config type 1 event bits: wake on these rekey events. */
#define WOW_EVENT_PTK_REKEY	(1u << 9)
#define WOW_EVENT_GTK_FAILURE	(1u << 10)
#define WAKE_PTK_REKEY		0x40000000u
#define WAKE_GTK_FAILURE	0x20000000u

/* Shared-key table and per-pair cipher nibbles (Linux MT_SKEY*). */
#define WLAN_SKEY(bss, idx)	(0xAC00u + (4u * (bss) + (idx)) * 32u)
#define WLAN_SKEY_MODE(bss)	(0xB000u + ((bss) >> 1) * 4u)

#define RX_U2M			(1u << 4)
#define RX_MCAST_BCAST		(3u << 5)
#define RX_L2PAD		(1u << 14)
#define RX_DECRYPTED		(1u << 16)

#define TX_WCID_AP		1u
#define TXWI_PHY_OFDM		0x40u

struct key_slot {
	uint8_t key[16];
	uint8_t mic[2][8];
	uint8_t cipher;
	uint8_t length;
};

static struct {
	uint8_t ptk[PTK_BYTES];		/* KCK | KEK | TK | MIC keys (0xf9a8) */
	uint8_t replay[REPLAY_BYTES];	/* EAPOL replay counter (0xf9a0) */
	uint8_t gtk[GTK_MAX_BYTES];	/* Last GTK (0xf9e8) */
	uint8_t group_index;		/* GTK key index (0xfb14) */
	uint8_t pairwise_encryption;	/* (0xfb15) */
	uint8_t group_encryption;	/* (0xfb16) */
	uint8_t rsn;			/* WPA2 descriptor (0xfb17) */
	uint8_t version3;		/* Key descriptor version 3 (0xfb18) */
	/* Key contexts for BSS 0, IMILAB 0xfa08: slot 0 is the pairwise key
	 * and also GTK index 0, as in IMILAB. */
	struct key_slot slot[4];
} keys MT7601U_GAP_BSS;

/* Decrypted key data, then the outgoing frame; never needed together. Key
 * data beyond 192 bytes (a GTK KDE is about 40) is refused. */
static union {
	uint8_t key_data[192];
	uint8_t frame[24u + 8u + 4u + EAPOL_MSG2_BODY];
} scratch MT7601U_LATE_BSS;

static void wipe(volatile uint8_t *p, unsigned length)
{
	while (length-- != 0u)
		*p++ = 0;
}

static void copy(uint8_t *dst, const uint8_t *src, unsigned length)
{
	while (length-- != 0u)
		*dst++ = *src++;
}

static uint8_t payload_byte(const uint8_t *payload, uint16_t length,
		unsigned offset)
{
	/* IMILAB reads its fixed layout regardless of length. */
	return offset < length ? payload[offset] : 0u;
}

/* IMILAB 0x07cc, WPAInstallPairwiseKey: slot 0 from the PTK's TK. */
static void install_pairwise_key(void)
{
	struct key_slot *slot = &keys.slot[0];

	wipe((volatile uint8_t *)slot, sizeof(*slot));
	if (keys.pairwise_encryption == ENCRYPTION_TKIP) {
		slot->cipher = CIPHER_TKIP;
	} else if (keys.pairwise_encryption == ENCRYPTION_AES) {
		slot->cipher = CIPHER_AES;
	} else {
		mt7601u_log_printf("%s : (EncrypType-%d) Not support \n",
				   "WPAInstallPairwiseKey", keys.pairwise_encryption);
		return;
	}
	slot->length = 16u;
	copy(slot->key, keys.ptk + PTK_TK_OFFSET, 16u);
	if (slot->cipher == CIPHER_TKIP) {
		copy(slot->mic[0], keys.ptk + PTK_MIC_OFFSET + 8u, 8u);
		copy(slot->mic[1], keys.ptk + PTK_MIC_OFFSET, 8u);
	}
}

uint32_t mt7601u_rekey_config(const uint8_t *payload, uint16_t length)
{
	uint8_t flags = payload_byte(payload, length, 4u);
	unsigned i;

	mt7601u_rekey_reset();
	for (i = 0; i < PTK_BYTES; i++)
		keys.ptk[i] = payload_byte(payload, length, 8u + i);
	for (i = 0; i < REPLAY_BYTES; i++)
		keys.replay[i] = payload_byte(payload, length, 0x48u + i);
	keys.group_index = payload_byte(payload, length, 0x50u);
	keys.pairwise_encryption = payload_byte(payload, length, 0x51u);
	keys.group_encryption = payload_byte(payload, length, 0x53u);
	keys.rsn = (uint8_t)(flags & 1u);
	keys.version3 = (uint8_t)((flags >> 1) & 1u);
	mt7601u_power_set_aid(payload_byte(payload, length, 0x52u));
	install_pairwise_key();
	return 0u;
}

void mt7601u_rekey_reset(void)
{
	wipe((volatile uint8_t *)&keys, sizeof(keys));
	wipe((volatile uint8_t *)&scratch, sizeof(scratch));
	mt7601u_crypto_wipe();
}

static int differ(const uint8_t *a, const uint8_t *b, unsigned length)
{
	uint8_t d = 0;

	while (length-- != 0u)
		d |= (uint8_t)(*a++ ^ *b++);
	return d != 0u;
}

static unsigned be16(const uint8_t *p)
{
	return (unsigned)p[0] << 8 | p[1];
}

/* IMILAB 0x0558: key bytes, both MIC keys, then the cipher nibble. */
static void write_shared_key(unsigned bss, unsigned idx,
		const struct key_slot *slot)
{
	uint32_t base = WLAN_SKEY(bss, idx), shift = (bss & 1u) * 16u + idx * 4u;
	const uint8_t *parts[3] = { slot->key, slot->mic[0], slot->mic[1] };
	unsigned i, w;

	for (i = 0; i < 3u; i++)
		for (w = 0; w < (i ? 2u : 4u); w++) {
			const uint8_t *p = parts[i] + 4u * w;

			WLAN_REG(base + (i ? 16u + 8u * (i - 1u) : 0u) + 4u * w) =
				(uint32_t)p[0] | (uint32_t)p[1] << 8 |
				(uint32_t)p[2] << 16 | (uint32_t)p[3] << 24;
		}
	WLAN_REG(WLAN_SKEY_MODE(bss)) = (WLAN_REG(WLAN_SKEY_MODE(bss)) &
		~(0xFu << shift)) | ((uint32_t)(slot->cipher & 0xFu) << shift);
}

/* IMILAB 0x06e0, WPAInstallSharedKey for BSS 0. */
static void install_shared_key(unsigned idx, const uint8_t *gtk)
{
	struct key_slot *slot = &keys.slot[idx];
	uint8_t encryption = keys.group_encryption;

	wipe((volatile uint8_t *)slot, sizeof(*slot));
	slot->cipher = encryption == ENCRYPTION_TKIP ? CIPHER_TKIP :
		encryption == ENCRYPTION_AES ? CIPHER_AES :
		encryption == ENCRYPTION_WEP ? CIPHER_WEP104 : 0u;
	mt7601u_log_printf("%s, CipherAlg:%d, BssIdx:%d, KeyIdx:%d \n",
			   "WPAInstallSharedKey", slot->cipher, 0, idx);
	slot->length = 16u;
	copy(slot->key, gtk, 16u);
	if (slot->cipher == CIPHER_TKIP) {
		copy(slot->mic[0], gtk + 24, 8u);
		copy(slot->mic[1], gtk + 16, 8u);
	}
	write_shared_key(0u, idx, slot);
}

/* IMILAB 0x2c94: 1 if a > b as a big-endian number, 2 if smaller, 0 if
 * equal. */
static unsigned compare(const uint8_t *a, const uint8_t *b, unsigned length)
{
	unsigned i;

	for (i = 0; i < length; i++)
		if (a[i] != b[i])
			return a[i] > b[i] ? 1u : 2u;
	return 0u;
}

/* IMILAB 0x0878 for group message 1: the GTK, then its install. */
static int install_group_key(const uint8_t *data, unsigned length,
		unsigned idx)
{
	const uint8_t *gtk = data;
	unsigned gtk_length = length, offset;

	if (keys.rsn) {
		gtk_length = 0u;
		for (offset = 0; offset + 2u <= length &&
				data[offset + 1] + 2u + offset <= length;
				offset += data[offset + 1] + 2u) {
			const uint8_t *kde = data + offset;

			if (kde[0] == 0xDDu && kde[1] >= 6u && kde[2] == 0x00u &&
			    kde[3] == 0x0Fu && kde[4] == 0xACu && kde[5] == 1u) {
				gtk_length = kde[1] - 6u;
				idx = kde[6] & 3u;
				if (gtk_length < 16u) {
					mt7601u_log_printf("ERROR: GTK Key length too short (%d) \n",
							   gtk_length);
					return 0;
				}
				gtk = kde + 8;
			}
		}
		if (gtk_length == 0u)
			return 0;
	}
	if (gtk_length < 16u || gtk_length > GTK_MAX_BYTES)
		return 0;
	copy(keys.gtk, gtk, gtk_length);
	keys.group_index = (uint8_t)idx;
	install_shared_key(idx, keys.gtk);
	return 1;
}

/* IMILAB 0x0c5c for group message 1: replay counter, MIC, key data. */
static int check_group_msg1(uint8_t *e, unsigned length)
{
	static const uint8_t zero[REPLAY_BYTES];
	uint8_t received[16], computed[20];
	unsigned version = e[EAPOL_INFO_LO] & 7u, total, data_length;
	uint8_t *data = scratch.key_data;

	if (length < EAPOL_DATA)
		return 0;
	/* A newer counter, or an all-zero one, is accepted. */
	if (compare(e + EAPOL_REPLAY, keys.replay, REPLAY_BYTES) != 1u &&
	    compare(e + EAPOL_REPLAY, zero, REPLAY_BYTES) != 0u)
		return 0;
	total = be16(e + EAPOL_LENGTH) + 4u;
	if (total > length || total < EAPOL_DATA)
		return 0;
	copy(received, e + EAPOL_MIC, 16u);
	wipe(e + EAPOL_MIC, 16u);
	wipe(computed, sizeof(computed));
	/* IMILAB records the pairwise type the descriptor version implies.
	 * Version 3 (AES-CMAC) has no MIC routine there and always fails. */
	if (version == 1u) {
		keys.pairwise_encryption = ENCRYPTION_TKIP;
		mt7601u_hmac_md5(keys.ptk + KCK_OFFSET, e, total, computed);
	} else if (version == 2u) {
		keys.pairwise_encryption = ENCRYPTION_AES;
		mt7601u_hmac_sha1(keys.ptk + KCK_OFFSET, e, total, computed);
	}
	if (differ(received, computed, 16u))
		return 0;
	data_length = be16(e + EAPOL_DATA_LENGTH);
	if (data_length == 0u)
		return 1;
	if (EAPOL_DATA + data_length > total || data_length > sizeof(scratch.key_data))
		return 0;
	if (version == 2u) {
		if (mt7601u_aes_unwrap(keys.ptk + KEK_OFFSET, e + EAPOL_DATA,
				data_length, data))
			return 0;
		data_length -= 8u;
		e[EAPOL_DATA_LENGTH] = (uint8_t)(data_length >> 8);
		e[EAPOL_DATA_LENGTH + 1] = (uint8_t)data_length;
	} else {
		/* RC4 with EAPOL-Key IV | KEK, first 256 bytes discarded. */
		uint8_t rc4_key[32];

		copy(rc4_key, e + EAPOL_IV, 16u);
		copy(rc4_key + 16, keys.ptk + KEK_OFFSET, 16u);
		mt7601u_rc4(rc4_key, sizeof(rc4_key), 256u, e + EAPOL_DATA, data,
			    data_length);
		wipe(rc4_key, sizeof(rc4_key));
	}
	/* IMILAB passes the low byte of the key data length. */
	return install_group_key(data, e[EAPOL_DATA_LENGTH + 1],
		keys.rsn ? 0u : (e[EAPOL_INFO_LO] >> 4) & 3u);
}

/* IMILAB 0x0a74 for group message 2, 0x09a0 for its MIC, then 0x28bc: an
 * 802.11 data frame to the AP, protected with the pairwise key. */
static void send_group_msg2(unsigned old_index)
{
	const uint8_t *station, *bssid;
	uint8_t *f = scratch.frame, *e = f + 32, mic[20];
	unsigned version = keys.version3 ? 3u :
		keys.pairwise_encryption == ENCRYPTION_AES ? 2u : 1u;
	const struct key_slot *pairwise = &keys.slot[0];
	unsigned protect = pairwise->cipher != 0u && pairwise->length != 0u;

	mt7601u_wow_addresses(&station, &bssid);
	wipe(f, sizeof(scratch.frame));
	e[0] = 1u;
	e[1] = 3u;
	e[EAPOL_LENGTH + 1] = EAPOL_MSG2_BODY;
	e[EAPOL_DESCRIPTOR] = keys.rsn ? 2u : 0xFEu;
	e[EAPOL_INFO_HI] = INFO_HI_MIC | INFO_HI_SECURE;
	e[EAPOL_INFO_LO] = (uint8_t)version;
	if (!keys.rsn) {
		/* WPA reports the key index it held before this rekey. */
		e[EAPOL_INFO_LO] |= (uint8_t)((old_index & 3u) << 4);
		e[EAPOL_KEY_LENGTH + 1] =
			keys.pairwise_encryption == ENCRYPTION_TKIP ? 0x20u : 0x10u;
	}
	copy(e + EAPOL_REPLAY, keys.replay, REPLAY_BYTES);
	if (version == 2u)
		mt7601u_hmac_sha1(keys.ptk + KCK_OFFSET, e, 4u + EAPOL_MSG2_BODY, mic);
	else
		mt7601u_hmac_md5(keys.ptk + KCK_OFFSET, e, 4u + EAPOL_MSG2_BODY, mic);
	copy(e + EAPOL_MIC, mic, 16u);

	mt7601u_log_printf("%s cipher:%d, keyIdx:%d \n", "STAFindCipherAlgorithm",
			   protect ? pairwise->cipher : 0u, protect ? 0u : 0xFFu);
	f[0] = 0x08u;
	f[1] = (uint8_t)(1u | (protect ? 0x40u : 0u));
	copy(f + 4, bssid, 6u);
	copy(f + 10, station, 6u);
	copy(f + 16, bssid, 6u);
	f[24] = 0xAAu;
	f[25] = 0xAAu;
	f[26] = 0x03u;
	f[30] = 0x88u;
	f[31] = 0x8Eu;
	if (mt7601u_cpu_tx(f, sizeof(scratch.frame), TX_WCID_AP, TXWI_PHY_OFDM))
		mt7601u_log_printf("%s, apiQU_Dequeue fail \n", "PeerGroupMsg1Action");
	wipe(f, sizeof(scratch.frame));
}

/* IMILAB 0x0eac. */
static void group_msg1(uint8_t *e, unsigned length)
{
	unsigned old_index = keys.group_index;
	int valid = check_group_msg1(e, length);

	wipe((volatile uint8_t *)&scratch, sizeof(scratch));
	if (!valid) {
		mt7601u_crypto_wipe();
		if (mt7601u_wow_events() & WOW_EVENT_GTK_FAILURE)
			mt7601u_wow_wake(WAKE_GTK_FAILURE);
		return;
	}
	copy(keys.replay, e + EAPOL_REPLAY, REPLAY_BYTES);
	send_group_msg2(old_index);
	mt7601u_crypto_wipe();
}

/* IMILAB 0x0ff4: an EAPOL-Key frame from the AP. */
static void eapol_key(uint8_t *e, unsigned length)
{
	uint8_t hi, lo;

	if (length < EAPOL_INFO_LO + 1u)
		return;
	hi = e[EAPOL_INFO_HI];
	lo = e[EAPOL_INFO_LO];
	if ((lo & INFO_LO_ACK) == 0u)
		return;
	if ((hi & 0x0Eu) == 0u && (lo & INFO_LO_PAIRWISE) != 0u) {
		/* 4-way message 1: the AP renews the PTK; only the host can. */
		if ((hi & INFO_HI_MIC) == 0u) {
			mt7601u_log_printf("PeerPairMsg1Action \n");
			if (mt7601u_wow_events() & WOW_EVENT_PTK_REKEY)
				mt7601u_wow_wake(WAKE_PTK_REKEY);
		}
	} else if ((hi & 0x0Fu) == (INFO_HI_MIC | INFO_HI_SECURE) &&
		   (lo & INFO_LO_PAIRWISE) == 0u) {
		group_msg1(e, length);
	}
}

void mt7601u_rekey_receive(const uint8_t *frame, unsigned length,
		uint32_t rxinfo, const uint8_t *rxwi)
{
	static const uint8_t rfc1042[6] = { 0xAA, 0xAA, 0x03, 0x00, 0x00, 0x00 };
	static const uint8_t tunnel[6] = { 0xAA, 0xAA, 0x03, 0x00, 0x00, 0xF8 };
	const uint8_t *station, *bssid;
	unsigned header = 24u, pad;
	uint8_t *body;

	mt7601u_wow_addresses(&station, &bssid);
	(void)station;
	(void)rxwi;
	if (length < header)
		return;
	if ((frame[0] & 0x40u) != 0u) {
		mt7601u_log_printf("no data +++\n");
		return;
	}
	if ((rxinfo & RX_MCAST_BCAST) != 0u && differ(frame + 10, bssid, 6u))
		return;
	if ((frame[1] & 0x40u) != 0u && (rxinfo & RX_DECRYPTED) == 0u) {
		mt7601u_log_printf("Not descrypted, RxWI_bssid:%d +++\n",
				   rxwi ? (rxwi[1] >> 2) & 7u : 0u);
		return;
	}
	if ((frame[0] & 0x80u) != 0u)
		header += 2u;
	if ((frame[1] & 0x80u) != 0u) {
		header += 4u;
		mt7601u_log_printf("+++HTC, PHY mode:%d \n", rxwi ? rxwi[7] >> 6 : 0u);
	}
	pad = (rxinfo & RX_L2PAD) != 0u ? 2u : 0u;
	if (length < header + 8u)
		return;
	/* The routed buffer is the firmware's own DMA buffer: IMILAB rewrites
	 * the MIC and key-data length in place. */
	body = (uint8_t *)(uintptr_t)(frame + header + pad);
	if (differ(body, rfc1042, 6u) && differ(body, tunnel, 6u)) {
		mt7601u_log_printf("LLC not match\n");
		return;
	}
	if (body[6] == 0x88u && body[7] == 0x8Eu && length >= header + 10u &&
	    body[9] == 3u) {
		mt7601u_log_printf("EAPOL KEY +++\n");
		eapol_key(body + 8, length - header - 8u);
	}
}
