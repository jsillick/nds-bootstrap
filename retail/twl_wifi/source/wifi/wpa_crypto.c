/*
 *   This file is part of Luma3DS
 *   Copyright (C) 2026 Luma3DS contributors
 *
 *   This program is free software: you can redistribute it and/or modify
 *   it under the terms of the GNU General Public License as published by
 *   the Free Software Foundation, either version 3 of the License, or
 *   (at your option) any later version.
 *
 *   This program is distributed in the hope that it will be useful,
 *   but WITHOUT ANY WARRANTY; without even the implied warranty of
 *   MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *   GNU General Public License for more details.
 *
 *   You should have received a copy of the GNU General Public License
 *   along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#include <string.h>
#include "types.h"
#include "wifi/wpa_crypto.h"
#include "platform.h"


// SHA-1 and MD5 share everything except the block function and the byte order. MD5 is only for WPA1 with TKIP.
typedef struct
{
	u32 state[5];
	u32 size; // Total bytes hashed.
	bool md5;
	u8 block[64];
} Hash;



static u32 rol(const u32 val, const u32 n)
{
	return val<<n | val>>(32 - n);
}

static void sha1Block(u32 state[5], const u8 block[64])
{
	u32 w[80];
	for(u32 i = 0; i < 16; i++)
		w[i] = (u32)block[i * 4]<<24 | (u32)block[i * 4 + 1]<<16 | (u32)block[i * 4 + 2]<<8 | block[i * 4 + 3];
	for(u32 i = 16; i < 80; i++) w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);

	u32 a = state[0], b = state[1], c = state[2], d = state[3], e = state[4];
	for(u32 i = 0; i < 80; i++)
	{
		if(i % 20 == 0) coPoll();

		u32 f;
		if(i < 20)      f = ((b & c) | (~b & d)) + 0x5A827999u;
		else if(i < 40) f = (b ^ c ^ d) + 0x6ED9EBA1u;
		else if(i < 60) f = ((b & c) | (b & d) | (c & d)) + 0x8F1BBCDCu;
		else            f = (b ^ c ^ d) + 0xCA62C1D6u;

		const u32 tmp = rol(a, 5) + f + e + w[i];
		e = d;
		d = c;
		c = rol(b, 30);
		b = a;
		a = tmp;
	}

	state[0] += a;
	state[1] += b;
	state[2] += c;
	state[3] += d;
	state[4] += e;
}

static void md5Block(u32 state[4], const u8 block[64])
{
	static const u32 k[64] =
	{
		0xD76AA478u, 0xE8C7B756u, 0x242070DBu, 0xC1BDCEEEu, 0xF57C0FAFu, 0x4787C62Au, 0xA8304613u, 0xFD469501u,
		0x698098D8u, 0x8B44F7AFu, 0xFFFF5BB1u, 0x895CD7BEu, 0x6B901122u, 0xFD987193u, 0xA679438Eu, 0x49B40821u,
		0xF61E2562u, 0xC040B340u, 0x265E5A51u, 0xE9B6C7AAu, 0xD62F105Du, 0x02441453u, 0xD8A1E681u, 0xE7D3FBC8u,
		0x21E1CDE6u, 0xC33707D6u, 0xF4D50D87u, 0x455A14EDu, 0xA9E3E905u, 0xFCEFA3F8u, 0x676F02D9u, 0x8D2A4C8Au,
		0xFFFA3942u, 0x8771F681u, 0x6D9D6122u, 0xFDE5380Cu, 0xA4BEEA44u, 0x4BDECFA9u, 0xF6BB4B60u, 0xBEBFBC70u,
		0x289B7EC6u, 0xEAA127FAu, 0xD4EF3085u, 0x04881D05u, 0xD9D4D039u, 0xE6DB99E5u, 0x1FA27CF8u, 0xC4AC5665u,
		0xF4292244u, 0x432AFF97u, 0xAB9423A7u, 0xFC93A039u, 0x655B59C3u, 0x8F0CCC92u, 0xFFEFF47Du, 0x85845DD1u,
		0x6FA87E4Fu, 0xFE2CE6E0u, 0xA3014314u, 0x4E0811A1u, 0xF7537E82u, 0xBD3AF235u, 0x2AD7D2BBu, 0xEB86D391u
	};
	static const u8 shifts[16] = {7, 12, 17, 22, 5, 9, 14, 20, 4, 11, 16, 23, 6, 10, 15, 21};

	u32 a = state[0], b = state[1], c = state[2], d = state[3];
	for(u32 i = 0; i < 64; i++)
	{
		if(i % 16 == 0) coPoll();

		u32 f, g;
		if(i < 16)      { f = (b & c) | (~b & d); g = i; }
		else if(i < 32) { f = (d & b) | (~d & c); g = 5 * i + 1; }
		else if(i < 48) { f = b ^ c ^ d;          g = 3 * i + 5; }
		else            { f = c ^ (b | ~d);       g = 7 * i; }

		const u8 *const w = &block[(g % 16) * 4];
		f += a + k[i] + (w[0] | (u32)w[1]<<8 | (u32)w[2]<<16 | (u32)w[3]<<24);
		a = d;
		d = c;
		c = b;
		b += rol(f, shifts[i / 16 * 4 + i % 4]);
	}

	state[0] += a;
	state[1] += b;
	state[2] += c;
	state[3] += d;
}

static void hashInit(Hash *const ctx, const bool md5)
{
	*ctx = (Hash){{0x67452301u, 0xEFCDAB89u, 0x98BADCFEu, 0x10325476u, 0xC3D2E1F0u}, 0, md5, {0}};
}

static void hashUpdate(Hash *const ctx, const void *const data, u32 size)
{
	const u8 *data8 = (const u8*)data;
	while(size > 0)
	{
		const u32 pos = ctx->size % 64;
		const u32 copy = (size > 64 - pos ? 64 - pos : size);
		memcpy(&ctx->block[pos], data8, copy);
		ctx->size += copy;
		data8 += copy;
		size -= copy;

		if(ctx->size % 64 == 0) (ctx->md5 ? md5Block : sha1Block)(ctx->state, ctx->block);
	}
}

// Returns the size of the hash.
static u32 hashFinal(Hash *const ctx, u8 out[SHA1_SIZE])
{
	// The size is limited to 512 MiB. More than enough for us.
	const u32 bits = ctx->size * 8;
	const u8 end = 0x80;
	const u8 zero = 0;
	hashUpdate(ctx, &end, 1);
	while(ctx->size % 64 != 56) hashUpdate(ctx, &zero, 1);

	// Little endian for MD5, big endian for SHA-1.
	const u32 swap = (ctx->md5 ? 0 : 3);
	u8 sizeBytes[8] = {0};
	for(u32 i = 0; i < 4; i++) sizeBytes[ctx->md5 ? i : 7 - i] = bits>>(i * 8);
	hashUpdate(ctx, sizeBytes, 8);

	const u32 outSize = (ctx->md5 ? MD5_SIZE : SHA1_SIZE);
	for(u32 i = 0; i < outSize; i++) out[i] = ctx->state[i / 4]>>((i % 4 ^ swap) * 8);

	return outSize;
}

// The contexts are reusable to avoid hashing the key every time.
static void hmacInit(Hash *const inner, Hash *const outer, const void *const key, const u32 keySize, const bool md5)
{
	u8 pad[64] = {0};
	if(keySize > sizeof(pad))
	{
		hashInit(inner, md5);
		hashUpdate(inner, key, keySize);
		hashFinal(inner, pad);
	}
	else memcpy(pad, key, keySize);

	for(u32 i = 0; i < sizeof(pad); i++) pad[i] ^= 0x36;
	hashInit(inner, md5);
	hashUpdate(inner, pad, sizeof(pad));

	for(u32 i = 0; i < sizeof(pad); i++) pad[i] ^= 0x36 ^ 0x5C;
	hashInit(outer, md5);
	hashUpdate(outer, pad, sizeof(pad));
}

static void hmacFinal(Hash *const inner, const Hash *const outerInit, u8 out[SHA1_SIZE])
{
	Hash outer = *outerInit;
	const u32 size = hashFinal(inner, out);
	hashUpdate(&outer, out, size);
	hashFinal(&outer, out);
}

static void hmac(const bool md5, const void *const key, const u32 keySize, const void *const data, const u32 size,
                 u8 out[SHA1_SIZE])
{
	Hash inner, outer;
	hmacInit(&inner, &outer, key, keySize, md5);
	hashUpdate(&inner, data, size);
	hmacFinal(&inner, &outer, out);
}

void hmacSha1(const void *const key, const u32 keySize, const void *const data, const u32 size, u8 out[SHA1_SIZE])
{
	hmac(false, key, keySize, data, size, out);
}

void hmacMd5(const void *const key, const u32 keySize, const void *const data, const u32 size, u8 out[MD5_SIZE])
{
	u8 tmp[SHA1_SIZE];
	hmac(true, key, keySize, data, size, tmp);
	memcpy(out, tmp, MD5_SIZE);
}

void wpaPrf(const void *const key, const u32 keySize, const char *const label,
            const void *const data, const u32 size, u8 *out, u32 outSize)
{
	Hash innerInit, outer;
	hmacInit(&innerInit, &outer, key, keySize, false);
	hashUpdate(&innerInit, label, strlen(label) + 1); // Including the termination.
	hashUpdate(&innerInit, data, size);

	for(u8 i = 0; outSize > 0; i++)
	{
		u8 hash[SHA1_SIZE];
		Hash inner = innerInit;
		hashUpdate(&inner, &i, 1);
		hmacFinal(&inner, &outer, hash);

		const u32 copy = (outSize > SHA1_SIZE ? SHA1_SIZE : outSize);
		memcpy(out, hash, copy);
		out += copy;
		outSize -= copy;
	}
}

void rc4Skip(const u8 *const key, const u32 keySize, const u32 skip, u8 *const data, const u32 size)
{
	u8 s[256];
	for(u32 i = 0; i < 256; i++) s[i] = i;

	u8 j = 0;
	for(u32 i = 0; i < 256; i++)
	{
		j += s[i] + key[i % keySize];
		const u8 tmp = s[i];
		s[i] = s[j];
		s[j] = tmp;
	}

	u8 i = 0;
	j = 0;
	for(u32 n = 0; n < skip + size; n++)
	{
		i++;
		j += s[i];
		const u8 tmp = s[i];
		s[i] = s[j];
		s[j] = tmp;
		if(n >= skip) data[n - skip] ^= s[(u8)(s[i] + s[j])];
	}
	memset(s, 0, sizeof(s));
}

static u8 gfMul(u8 a, u8 b)
{
	u8 res = 0;
	while(b != 0)
	{
		if(b & 1) res ^= a;
		a = a<<1 ^ (a & 0x80 ? 0x1B : 0);
		b >>= 1;
	}

	return res;
}

static u8 g_sbox[256], g_inverse[256];
static u32 g_mixTable[256]; // Inverse column mix of the first byte of a column.

void aesPrepare(void)
{
	static bool done = false;
	if(done) return;

	u8 p = 1, q = 1;
	do
	{
		coPoll();
		p = gfMul(p, 3);
		q = gfMul(q, 0xF6); // Inverse of 3.

		const u32 tmp = q * 0x101u;
		const u8 val = (tmp ^ tmp>>4 ^ tmp>>5 ^ tmp>>6 ^ tmp>>7) ^ 0x63;
		g_sbox[p] = val;
		g_inverse[val] = p;
	} while(p != 1);

	g_sbox[0] = 0x63;
	g_inverse[0x63] = 0;

	for(u32 i = 0; i < 256; i++)
	{
		coPoll();
		g_mixTable[i] = gfMul(i, 14) | (u32)gfMul(i, 9)<<8 | (u32)gfMul(i, 13)<<16 | (u32)gfMul(i, 11)<<24;
	}
	done = true;
}

static void aesExpandKey(const u8 key[16], u8 keys[176])
{
	memcpy(keys, key, 16);
	u8 rcon = 1;
	for(u32 i = 16; i < 176; i += 4)
	{
		u8 tmp[4];
		memcpy(tmp, &keys[i - 4], 4);
		if(i % 16 == 0)
		{
			const u8 first = tmp[0];
			tmp[0] = g_sbox[tmp[1]] ^ rcon;
			tmp[1] = g_sbox[tmp[2]];
			tmp[2] = g_sbox[tmp[3]];
			tmp[3] = g_sbox[first];
			rcon = gfMul(rcon, 2);
		}
		for(u32 j = 0; j < 4; j++) keys[i + j] = keys[i - 16 + j] ^ tmp[j];
	}
}

static void aesDecryptBlock(const u8 keys[176], u8 block[16])
{
	for(u32 i = 0; i < 16; i++) block[i] ^= keys[160 + i];

	for(u32 round = 10; round-- > 0;)
	{
		coPoll();
		// Inverse row shift and substitution.
		u8 tmp[16];
		for(u32 i = 0; i < 16; i++) tmp[(i + i % 4 * 4) % 16] = g_inverse[block[i]];
		for(u32 i = 0; i < 16; i++) block[i] = tmp[i] ^ keys[round * 16 + i];
		if(round == 0) break;

		for(u32 i = 0; i < 16; i += 4)
		{
			const u32 col = g_mixTable[block[i]] ^ rol(g_mixTable[block[i + 1]], 8) ^
			                rol(g_mixTable[block[i + 2]], 16) ^ rol(g_mixTable[block[i + 3]], 24);
			for(u32 j = 0; j < 4; j++) block[i + j] = col>>(8 * j);
		}
	}
}

bool aesUnwrap(const u8 key[16], const u8 *const in, const u32 size, u8 *const out)
{
	if(size < 24 || size % 8 != 0) return false;

	u8 keys[176];
	aesPrepare();
	aesExpandKey(key, keys);

	const u32 n = size / 8 - 1;
	u8 block[16];
	memcpy(block, in, 8);
	memmove(out, in + 8, n * 8);

	for(u32 j = 6; j-- > 0;)
	{
		for(u32 i = n; i > 0; i--)
		{
			const u32 t = n * j + i;
			for(u32 k = 0; k < 4; k++) block[4 + k] ^= t>>(24 - k * 8);
			memcpy(&block[8], &out[(i - 1) * 8], 8);
			aesDecryptBlock(keys, block);
			memcpy(&out[(i - 1) * 8], &block[8], 8);
		}
	}

	u8 diff = 0;
	for(u32 i = 0; i < 8; i++) diff |= block[i] ^ 0xA6;

	return diff == 0;
}
