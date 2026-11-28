#include "mt7601u_runtime.h"
#include "mt7601u_crypto.h"

/* MD5 (RFC 1321), SHA-1 (FIPS 180-4), HMAC (RFC 2104), AES-128 decryption
 * (FIPS 197) for RFC 3394 key unwrap, and RC4: the primitives IMILAB's
 * EAPOL-Key handling reaches through its boot ROM. Written for size. */

static uint32_t rol(uint32_t x, unsigned n)
{
	return (x << n) | (x >> (32u - n));
}

static uint32_t le32(const uint8_t *p)
{
	return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 |
		(uint32_t)p[3] << 24;
}

static uint32_t be32(const uint8_t *p)
{
	return (uint32_t)p[0] << 24 | (uint32_t)p[1] << 16 |
		(uint32_t)p[2] << 8 | (uint32_t)p[3];
}

static const uint32_t md5_k[64] = {
	0xd76aa478, 0xe8c7b756, 0x242070db, 0xc1bdceee, 0xf57c0faf, 0x4787c62a,
	0xa8304613, 0xfd469501, 0x698098d8, 0x8b44f7af, 0xffff5bb1, 0x895cd7be,
	0x6b901122, 0xfd987193, 0xa679438e, 0x49b40821, 0xf61e2562, 0xc040b340,
	0x265e5a51, 0xe9b6c7aa, 0xd62f105d, 0x02441453, 0xd8a1e681, 0xe7d3fbc8,
	0x21e1cde6, 0xc33707d6, 0xf4d50d87, 0x455a14ed, 0xa9e3e905, 0xfcefa3f8,
	0x676f02d9, 0x8d2a4c8a, 0xfffa3942, 0x8771f681, 0x6d9d6122, 0xfde5380c,
	0xa4beea44, 0x4bdecfa9, 0xf6bb4b60, 0xbebfbc70, 0x289b7ec6, 0xeaa127fa,
	0xd4ef3085, 0x04881d05, 0xd9d4d039, 0xe6db99e5, 0x1fa27cf8, 0xc4ac5665,
	0xf4292244, 0x432aff97, 0xab9423a7, 0xfc93a039, 0x655b59c3, 0x8f0ccc92,
	0xffeff47d, 0x85845dd1, 0x6fa87e4f, 0xfe2ce6e0, 0xa3014314, 0x4e0811a1,
	0xf7537e82, 0xbd3af235, 0x2ad7d2bb, 0xeb86d391,
};

static const uint8_t md5_shift[16] = {
	7, 12, 17, 22, 5, 9, 14, 20, 4, 11, 16, 23, 6, 10, 15, 21,
};

static struct {
	uint32_t h[5];
	uint32_t length;
	uint8_t block[64];
	uint8_t sha1;
} hash MT7601U_LATE_BSS;

/* AES round keys and the RC4 state are never live together. */
static union {
	uint8_t round_key[176];
	uint8_t rc4[256];
} work MT7601U_LATE_BSS;
#define round_key work.round_key
#define rc4_state work.rc4

static void md5_compress(void)
{
	uint32_t w[16], a = hash.h[0], b = hash.h[1], c = hash.h[2],
		d = hash.h[3], f, t;
	unsigned i, g;

	for (i = 0; i < 16u; i++)
		w[i] = le32(hash.block + 4u * i);
	for (i = 0; i < 64u; i++) {
		switch (i >> 4) {
		case 0: f = (b & c) | (~b & d); g = i; break;
		case 1: f = (d & b) | (~d & c); g = (5u * i + 1u) & 15u; break;
		case 2: f = b ^ c ^ d; g = (3u * i + 5u) & 15u; break;
		default: f = c ^ (b | ~d); g = (7u * i) & 15u; break;
		}
		t = d;
		d = c;
		c = b;
		b += rol(a + f + md5_k[i] + w[g], md5_shift[(i >> 4) * 4u + (i & 3u)]);
		a = t;
	}
	hash.h[0] += a;
	hash.h[1] += b;
	hash.h[2] += c;
	hash.h[3] += d;
}

static void sha1_compress(void)
{
	uint32_t w[16], a = hash.h[0], b = hash.h[1], c = hash.h[2],
		d = hash.h[3], e = hash.h[4], f, k, t;
	unsigned i;

	for (i = 0; i < 16u; i++)
		w[i] = be32(hash.block + 4u * i);
	for (i = 0; i < 80u; i++) {
		if (i >= 16u)
			w[i & 15u] = rol(w[(i + 13u) & 15u] ^ w[(i + 8u) & 15u] ^
				w[(i + 2u) & 15u] ^ w[i & 15u], 1);
		if (i < 20u) {
			f = (b & c) | (~b & d);
			k = 0x5a827999u;
		} else if (i < 40u) {
			f = b ^ c ^ d;
			k = 0x6ed9eba1u;
		} else if (i < 60u) {
			f = (b & c) | (b & d) | (c & d);
			k = 0x8f1bbcdcu;
		} else {
			f = b ^ c ^ d;
			k = 0xca62c1d6u;
		}
		t = rol(a, 5) + f + e + k + w[i & 15u];
		e = d;
		d = c;
		c = rol(b, 30);
		b = a;
		a = t;
	}
	hash.h[0] += a;
	hash.h[1] += b;
	hash.h[2] += c;
	hash.h[3] += d;
	hash.h[4] += e;
}

static void hash_init(int sha1)
{
	hash.h[0] = 0x67452301u;
	hash.h[1] = 0xefcdab89u;
	hash.h[2] = 0x98badcfeu;
	hash.h[3] = 0x10325476u;
	hash.h[4] = 0xc3d2e1f0u;
	hash.length = 0;
	hash.sha1 = (uint8_t)sha1;
}

static void hash_byte(uint8_t value)
{
	hash.block[hash.length & 63u] = value;
	if ((++hash.length & 63u) == 0u) {
		if (hash.sha1)
			sha1_compress();
		else
			md5_compress();
	}
}

/* Writes 16 (MD5) or 20 (SHA-1) bytes. */
static void hash_final(uint8_t *digest)
{
	uint32_t bits = hash.length << 3;
	unsigned i;

	hash_byte(0x80u);
	while ((hash.length & 63u) != 56u)
		hash_byte(0);
	for (i = 0; i < 8u; i++) {
		unsigned shift = hash.sha1 ? (7u - i) * 8u : i * 8u;

		hash_byte(shift < 32u ? (uint8_t)(bits >> shift) : 0u);
	}
	for (i = 0; i < (hash.sha1 ? 20u : 16u); i++) {
		uint32_t word = hash.h[i >> 2];
		unsigned shift = hash.sha1 ? (3u - (i & 3u)) * 8u : (i & 3u) * 8u;

		digest[i] = (uint8_t)(word >> shift);
	}
}

static void hmac(int sha1, const uint8_t *key, const uint8_t *data,
		uint32_t length, uint8_t *mac)
{
	uint8_t inner[20];
	uint32_t i;

	hash_init(sha1);
	for (i = 0; i < 64u; i++)
		hash_byte((uint8_t)((i < 16u ? key[i] : 0u) ^ 0x36u));
	for (i = 0; i < length; i++)
		hash_byte(data[i]);
	hash_final(inner);
	hash_init(sha1);
	for (i = 0; i < 64u; i++)
		hash_byte((uint8_t)((i < 16u ? key[i] : 0u) ^ 0x5cu));
	for (i = 0; i < (sha1 ? 20u : 16u); i++)
		hash_byte(inner[i]);
	hash_final(mac);
}

void mt7601u_hmac_md5(const uint8_t *key, const uint8_t *data,
		uint32_t length, uint8_t *mac)
{
	hmac(0, key, data, length, mac);
}

void mt7601u_hmac_sha1(const uint8_t *key, const uint8_t *data,
		uint32_t length, uint8_t *mac)
{
	hmac(1, key, data, length, mac);
}

static const uint8_t sbox[256] = {
	0x63, 0x7c, 0x77, 0x7b, 0xf2, 0x6b, 0x6f, 0xc5, 0x30, 0x01, 0x67, 0x2b, 0xfe, 0xd7, 0xab, 0x76,
	0xca, 0x82, 0xc9, 0x7d, 0xfa, 0x59, 0x47, 0xf0, 0xad, 0xd4, 0xa2, 0xaf, 0x9c, 0xa4, 0x72, 0xc0,
	0xb7, 0xfd, 0x93, 0x26, 0x36, 0x3f, 0xf7, 0xcc, 0x34, 0xa5, 0xe5, 0xf1, 0x71, 0xd8, 0x31, 0x15,
	0x04, 0xc7, 0x23, 0xc3, 0x18, 0x96, 0x05, 0x9a, 0x07, 0x12, 0x80, 0xe2, 0xeb, 0x27, 0xb2, 0x75,
	0x09, 0x83, 0x2c, 0x1a, 0x1b, 0x6e, 0x5a, 0xa0, 0x52, 0x3b, 0xd6, 0xb3, 0x29, 0xe3, 0x2f, 0x84,
	0x53, 0xd1, 0x00, 0xed, 0x20, 0xfc, 0xb1, 0x5b, 0x6a, 0xcb, 0xbe, 0x39, 0x4a, 0x4c, 0x58, 0xcf,
	0xd0, 0xef, 0xaa, 0xfb, 0x43, 0x4d, 0x33, 0x85, 0x45, 0xf9, 0x02, 0x7f, 0x50, 0x3c, 0x9f, 0xa8,
	0x51, 0xa3, 0x40, 0x8f, 0x92, 0x9d, 0x38, 0xf5, 0xbc, 0xb6, 0xda, 0x21, 0x10, 0xff, 0xf3, 0xd2,
	0xcd, 0x0c, 0x13, 0xec, 0x5f, 0x97, 0x44, 0x17, 0xc4, 0xa7, 0x7e, 0x3d, 0x64, 0x5d, 0x19, 0x73,
	0x60, 0x81, 0x4f, 0xdc, 0x22, 0x2a, 0x90, 0x88, 0x46, 0xee, 0xb8, 0x14, 0xde, 0x5e, 0x0b, 0xdb,
	0xe0, 0x32, 0x3a, 0x0a, 0x49, 0x06, 0x24, 0x5c, 0xc2, 0xd3, 0xac, 0x62, 0x91, 0x95, 0xe4, 0x79,
	0xe7, 0xc8, 0x37, 0x6d, 0x8d, 0xd5, 0x4e, 0xa9, 0x6c, 0x56, 0xf4, 0xea, 0x65, 0x7a, 0xae, 0x08,
	0xba, 0x78, 0x25, 0x2e, 0x1c, 0xa6, 0xb4, 0xc6, 0xe8, 0xdd, 0x74, 0x1f, 0x4b, 0xbd, 0x8b, 0x8a,
	0x70, 0x3e, 0xb5, 0x66, 0x48, 0x03, 0xf6, 0x0e, 0x61, 0x35, 0x57, 0xb9, 0x86, 0xc1, 0x1d, 0x9e,
	0xe1, 0xf8, 0x98, 0x11, 0x69, 0xd9, 0x8e, 0x94, 0x9b, 0x1e, 0x87, 0xe9, 0xce, 0x55, 0x28, 0xdf,
	0x8c, 0xa1, 0x89, 0x0d, 0xbf, 0xe6, 0x42, 0x68, 0x41, 0x99, 0x2d, 0x0f, 0xb0, 0x54, 0xbb, 0x16,
};

static uint8_t xtime(uint8_t x)
{
	return (uint8_t)((x << 1) ^ ((x & 0x80u) ? 0x1bu : 0u));
}

static uint8_t gf_mul(uint8_t x, uint8_t y)
{
	uint8_t r = 0;

	for (; y != 0u; y >>= 1, x = xtime(x))
		if (y & 1u)
			r ^= x;
	return r;
}

/* The inverse S-box by search: 256 bytes less than a second table, for a
 * routine that runs once per group rekey. */
static uint8_t inv_sbox(uint8_t value)
{
	unsigned i = 0;

	while (sbox[i] != value)
		i++;
	return (uint8_t)i;
}

static void aes_expand(const uint8_t *key)
{
	uint8_t rcon = 1, t[4], first;
	unsigned i, j;

	for (i = 0; i < 16u; i++)
		round_key[i] = key[i];
	for (i = 16; i < 176u; i += 4u) {
		for (j = 0; j < 4u; j++)
			t[j] = round_key[i - 4u + j];
		if ((i & 15u) == 0u) {
			first = t[0];
			t[0] = (uint8_t)(sbox[t[1]] ^ rcon);
			t[1] = sbox[t[2]];
			t[2] = sbox[t[3]];
			t[3] = sbox[first];
			rcon = xtime(rcon);
		}
		for (j = 0; j < 4u; j++)
			round_key[i + j] = (uint8_t)(round_key[i - 16u + j] ^ t[j]);
	}
}

static void aes_decrypt(uint8_t *s)
{
	static const uint8_t inv_mix[4] = { 14, 11, 13, 9 };
	uint8_t t[16];
	unsigned round = 10, i, r, c;

	for (i = 0; i < 16u; i++)
		s[i] ^= round_key[160u + i];
	while (round-- != 0u) {
		/* Inverse ShiftRows (column-major state) and SubBytes. */
		for (c = 0; c < 4u; c++)
			for (r = 0; r < 4u; r++)
				t[r + 4u * c] = inv_sbox(s[r + 4u * ((c - r) & 3u)]);
		for (i = 0; i < 16u; i++)
			s[i] = (uint8_t)(t[i] ^ round_key[16u * round + i]);
		if (round == 0u)
			break;
		for (c = 0; c < 4u; c++) {
			for (r = 0; r < 4u; r++)
				t[r] = s[4u * c + r];
			for (r = 0; r < 4u; r++)
				s[4u * c + r] = (uint8_t)(gf_mul(t[0], inv_mix[(4u - r) & 3u]) ^
					gf_mul(t[1], inv_mix[(5u - r) & 3u]) ^
					gf_mul(t[2], inv_mix[(6u - r) & 3u]) ^
					gf_mul(t[3], inv_mix[(7u - r) & 3u]));
		}
	}
}

int mt7601u_aes_unwrap(const uint8_t *kek, const uint8_t *in,
		uint32_t length, uint8_t *out)
{
	uint8_t a[8], b[16];
	uint32_t n, i, j, k;

	if (length < 16u || (length & 7u) != 0u)
		return 1;
	n = length / 8u - 1u;
	aes_expand(kek);
	for (k = 0; k < 8u; k++)
		a[k] = in[k];
	for (k = 0; k < n * 8u; k++)
		out[k] = in[8u + k];
	for (j = 6; j-- != 0u;)
		for (i = n; i != 0u; i--) {
			uint32_t t = n * j + i;

			for (k = 0; k < 8u; k++) {
				b[k] = a[k];
				b[8u + k] = out[(i - 1u) * 8u + k];
			}
			b[4] ^= (uint8_t)(t >> 24);
			b[5] ^= (uint8_t)(t >> 16);
			b[6] ^= (uint8_t)(t >> 8);
			b[7] ^= (uint8_t)t;
			aes_decrypt(b);
			for (k = 0; k < 8u; k++) {
				a[k] = b[k];
				out[(i - 1u) * 8u + k] = b[8u + k];
			}
		}
	return 0;
}

void mt7601u_rc4(const uint8_t *key, uint32_t key_length, uint32_t skip,
		const uint8_t *in, uint8_t *out, uint32_t length)
{
	uint32_t i, j = 0, n;
	uint8_t t;

	for (i = 0; i < 256u; i++)
		rc4_state[i] = (uint8_t)i;
	for (i = 0; i < 256u; i++) {
		j = (j + rc4_state[i] + key[i % key_length]) & 255u;
		t = rc4_state[i];
		rc4_state[i] = rc4_state[j];
		rc4_state[j] = t;
	}
	i = j = 0;
	for (n = 0; n < skip + length; n++) {
		i = (i + 1u) & 255u;
		j = (j + rc4_state[i]) & 255u;
		t = rc4_state[i];
		rc4_state[i] = rc4_state[j];
		rc4_state[j] = t;
		if (n >= skip)
			out[n - skip] = (uint8_t)(in[n - skip] ^
				rc4_state[(rc4_state[i] + rc4_state[j]) & 255u]);
	}
}

void mt7601u_crypto_wipe(void)
{
	volatile uint8_t *p = (volatile uint8_t *)&hash;
	unsigned i;

	for (i = 0; i < sizeof(hash); i++)
		p[i] = 0;
	p = (volatile uint8_t *)&work;
	for (i = 0; i < sizeof(work); i++)
		p[i] = 0;
}
