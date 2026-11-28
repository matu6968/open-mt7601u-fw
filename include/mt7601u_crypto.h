#ifndef MT7601U_CRYPTO_H
#define MT7601U_CRYPTO_H

#include <stdint.h>

/* Native replacements for the boot-ROM routines IMILAB's EAPOL rekey calls.
 * Keys are the 16-byte KCK/KEK of a PTK. Working state is static: callers
 * run in the foreground and never concurrently. */

/* HMAC with a 16-byte key. MD5 yields 16 bytes, SHA-1 20. */
void mt7601u_hmac_md5(const uint8_t *key, const uint8_t *data,
		uint32_t length, uint8_t *mac);
void mt7601u_hmac_sha1(const uint8_t *key, const uint8_t *data,
		uint32_t length, uint8_t *mac);

/* RFC 3394 AES-128 key unwrap; writes length - 8 bytes. Like IMILAB, the
 * integrity value is not checked (the EAPOL MIC already was). Returns 0,
 * or nonzero when length is not a multiple of 8 of at least 16. */
int mt7601u_aes_unwrap(const uint8_t *kek, const uint8_t *in,
		uint32_t length, uint8_t *out);

/* RC4 keyed with key[0..key_length), discarding `skip` keystream bytes. */
void mt7601u_rc4(const uint8_t *key, uint32_t key_length, uint32_t skip,
		const uint8_t *in, uint8_t *out, uint32_t length);

/* Clear all key-derived working state. */
void mt7601u_crypto_wipe(void);

#endif
