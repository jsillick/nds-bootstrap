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
#include "wifi/wpa.h"
#include "wifi/wpa_crypto.h"


#define IE_RSN             (48u)
#define IE_VENDOR          (221u)

#define EAPOL_TYPE_KEY     (3u)
#define DESCRIPTOR_RSN     (2u)
#define DESCRIPTOR_WPA1    (254u)

#define KEY_INFO_VERSION   (7u)
#define KEY_VERSION_TKIP   (1u)     // HMAC-MD5 signature and RC4 key encryption. If the pairwise cipher is TKIP.
#define KEY_VERSION_AES    (2u)     // HMAC-SHA1 signature and AES key wrap.
#define KEY_INFO_PAIRWISE  (1u<<3)
#define KEY_INFO_INDEX     (3u<<4)  // WPA1 only. Index of the group key.
#define KEY_INFO_INSTALL   (1u<<6)
#define KEY_INFO_ACK       (1u<<7)  // Set if it comes from the AP.
#define KEY_INFO_MIC       (1u<<8)
#define KEY_INFO_SECURE    (1u<<9)
#define KEY_INFO_ERROR     (1u<<10)
#define KEY_INFO_REQUEST   (1u<<11)
#define KEY_INFO_ENCRYPTED (1u<<12) // RSN only. WPA1 always encrypts the group key message and nothing else.

#define SUITE_TKIP         (2u)
#define SUITE_AES          (4u)
#define SUITE_PSK          (2u)     // Authentication.

#define RSN_CAP_PMF_REQUIRED  (1u<<6)

// All big endian.
typedef struct
{
	u8 version;
	u8 type;
	u8 size[2];       // Everything after this.
	u8 descriptor;
	u8 keyInfo[2];
	u8 keySize[2];
	u8 replayCounter[8];
	u8 nonce[32];
	u8 iv[16];
	u8 rsc[8];
	u8 keyId[8];
	u8 mic[16];
	u8 dataSize[2];
	u8 data[];
} KeyPacket;
static_assert(sizeof(KeyPacket) == 99, "Error: KeyPacket has the wrong size!");


static const u8 g_rsnOui[3] = {0x00, 0x0F, 0xAC};
static const u8 g_wpaOui[4] = {0x00, 0x50, 0xF2, 0x01}; // With the type of the WPA1 element.



static u32 getBe16(const u8 *const data)
{
	return (u32)data[0]<<8 | data[1];
}

static void putBe16(u8 *const data, const u32 val)
{
	data[0] = val>>8;
	data[1] = val;
}

static bool isWpa1Ie(const u8 *const ie)
{
	return ie[0] == IE_VENDOR && ie[1] >= 4 && memcmp(ie + 2, g_wpaOui, 4) == 0;
}

static u8 toCipher(const u32 suites)
{
	if(suites & 1u<<SUITE_AES)  return WPA_CIPHER_AES;
	if(suites & 1u<<SUITE_TKIP) return WPA_CIPHER_TKIP;
	return WPA_CIPHER_NONE;
}

// Returns the suite types of a list with our OUI as bits. Advances pos behind the list. 0 if the list is broken.
static u32 readSuites(const u8 *const data, const u32 size, u32 *const pos, const u8 *const oui)
{
	if(*pos + 2 > size) return 0;
	const u32 num = data[*pos] | (u32)data[*pos + 1]<<8;
	*pos += 2;
	if(num > (size - *pos) / 4) return 0;

	u32 found = 0;
	for(u32 i = 0; i < num; i++)
	{
		const u8 *const suite = &data[*pos + i * 4];
		if(memcmp(suite, oui, 3) == 0 && suite[3] < 32) found |= 1u<<suite[3];
	}
	*pos += num * 4;

	return found;
}

RsnInfo wpaParseRsn(const u8 *const ie)
{
	RsnInfo info = {false, isWpa1Ie(ie), WPA_CIPHER_NONE, WPA_CIPHER_NONE};
	if((ie[0] != IE_RSN && !info.wpa1) || ie[1] + 2u > WPA_MAX_IE_SIZE) return info;

	// The same after the type of the WPA1 element, only with another OUI and without capabilities.
	const u32 skip = (info.wpa1 ? 4 : 0);
	const u8 *const oui = (info.wpa1 ? g_wpaOui : g_rsnOui);
	const u8 *const data = ie + 2 + skip;
	const u32 size = ie[1] - skip;
	if(ie[1] < skip + 6 || data[0] != 1 || data[1] != 0) return info;

	const u8 *const group = data + 2;
	info.groupCipher = toCipher(memcmp(group, oui, 3) == 0 && group[3] < 32 ? 1u<<group[3] : 0);
	u32 pos = 6;
	info.pairwiseCipher = toCipher(readSuites(data, size, &pos, oui));
	const bool psk = (readSuites(data, size, &pos, oui) & 1u<<SUITE_PSK) != 0;

	const u32 caps = (!info.wpa1 && pos + 2 <= size ? data[pos] | (u32)data[pos + 1]<<8 : 0);
	info.usable = psk && info.groupCipher != WPA_CIPHER_NONE && info.pairwiseCipher != WPA_CIPHER_NONE &&
	              (caps & RSN_CAP_PMF_REQUIRED) == 0;

	return info;
}

void wpaMakeRsn(const RsnInfo *const info, u8 ie[WPA_OWN_IE_SIZE])
{
	// Version 1, group cipher, 1 pairwise cipher, 1 authentication (PSK), no capabilities (RSN only).
	const u8 *const oui = (info->wpa1 ? g_wpaOui : g_rsnOui);
	u8 *p = ie;
	*p++ = (info->wpa1 ? IE_VENDOR : IE_RSN);
	*p++ = (info->wpa1 ? 22 : 20);
	if(info->wpa1)
	{
		memcpy(p, g_wpaOui, 4);
		p += 4;
	}
	*p++ = 1;
	*p++ = 0;

	const u8 suites[3] = {(info->groupCipher == WPA_CIPHER_TKIP ? SUITE_TKIP : SUITE_AES),
	                      (info->pairwiseCipher == WPA_CIPHER_TKIP ? SUITE_TKIP : SUITE_AES), SUITE_PSK};
	for(u32 i = 0; i < 3; i++)
	{
		if(i != 0)
		{
			*p++ = 1;
			*p++ = 0;
		}
		memcpy(p, oui, 3);
		p[3] = suites[i];
		p += 4;
	}
	if(!info->wpa1)
	{
		*p++ = 0;
		*p++ = 0;
	}
}

void wpaInit(Wpa *const wpa, const u8 pmk[32], const u8 ownMac[6], const u8 apMac[6],
             const u8 ownNonce[32], const u8 *const ownIe, const u8 *const apIe)
{
	memset(wpa, 0, sizeof(Wpa));
	memcpy(wpa->pmk, pmk, 32);
	memcpy(wpa->ownMac, ownMac, 6);
	memcpy(wpa->apMac, apMac, 6);
	memcpy(wpa->ownNonce, ownNonce, 32);
	if(ownIe[1] + 2u <= WPA_MAX_IE_SIZE) memcpy(wpa->ownIe, ownIe, ownIe[1] + 2u);
	if(apIe[1] + 2u <= WPA_MAX_IE_SIZE) memcpy(wpa->apIe, apIe, apIe[1] + 2u);
	wpa->rsn = wpaParseRsn(wpa->apIe);
}

static bool isTkip(const Wpa *const wpa)
{
	return wpa->rsn.pairwiseCipher == WPA_CIPHER_TKIP;
}

static void makePtk(Wpa *const wpa)
{
	// Smaller MAC, bigger MAC, smaller nonce, bigger nonce.
	u8 data[76];
	const bool ownMacFirst = memcmp(wpa->ownMac, wpa->apMac, 6) < 0;
	memcpy(&data[0], (ownMacFirst ? wpa->ownMac : wpa->apMac), 6);
	memcpy(&data[6], (ownMacFirst ? wpa->apMac : wpa->ownMac), 6);
	const bool ownNonceFirst = memcmp(wpa->ownNonce, wpa->apNonce, 32) < 0;
	memcpy(&data[12], (ownNonceFirst ? wpa->ownNonce : wpa->apNonce), 32);
	memcpy(&data[44], (ownNonceFirst ? wpa->apNonce : wpa->ownNonce), 32);

	// TKIP has 2 more signature keys after the key. The chip wants them in the same order as here.
	u8 ptk[64];
	wpa->pairwiseKeySize = (isTkip(wpa) ? 32 : 16);
	wpaPrf(wpa->pmk, 32, "Pairwise key expansion", data, sizeof(data), ptk, 32 + wpa->pairwiseKeySize);
	memcpy(wpa->kck, &ptk[0], 16);
	memcpy(wpa->kek, &ptk[16], 16);
	memcpy(wpa->pairwiseKey, &ptk[32], wpa->pairwiseKeySize);
	wpa->havePtk = true;
}

static void sign(const Wpa *const wpa, const void *const data, const u32 size, u8 mic[SHA1_SIZE])
{
	if(isTkip(wpa)) hmacMd5(wpa->kck, 16, data, size, mic);
	else            hmacSha1(wpa->kck, 16, data, size, mic);
}

static bool micValid(const Wpa *const wpa, const KeyPacket *const packet, const u32 size)
{
	// The signature is calculated with the signature field set to 0.
	u8 copy[512];
	if(size > sizeof(copy)) return false;
	memcpy(copy, packet, size);
	memset(((KeyPacket*)copy)->mic, 0, 16);

	u8 mic[SHA1_SIZE];
	sign(wpa, copy, size, mic);

	u8 diff = 0;
	for(u32 i = 0; i < 16; i++) diff |= mic[i] ^ packet->mic[i];

	return diff == 0;
}

static u32 makeReply(const Wpa *const wpa, const KeyPacket *const packet, const u32 keyInfo,
                     const u8 *const nonce, const u8 *const ie, u8 *const reply)
{
	const u32 ieSize = (ie != NULL ? ie[1] + 2u : 0);
	KeyPacket *const out = (KeyPacket*)reply;
	memset(out, 0, sizeof(KeyPacket));
	out->version    = 1;
	out->type       = EAPOL_TYPE_KEY;
	out->descriptor = (wpa->rsn.wpa1 ? DESCRIPTOR_WPA1 : DESCRIPTOR_RSN);
	putBe16(out->size, sizeof(KeyPacket) - 4 + ieSize);
	putBe16(out->keyInfo, (isTkip(wpa) ? KEY_VERSION_TKIP : KEY_VERSION_AES) | KEY_INFO_MIC | keyInfo);
	memcpy(out->replayCounter, packet->replayCounter, 8);
	if(nonce != NULL) memcpy(out->nonce, nonce, 32);
	putBe16(out->dataSize, ieSize);
	if(ie != NULL) memcpy(out->data, ie, ieSize);

	u8 mic[SHA1_SIZE];
	sign(wpa, out, sizeof(KeyPacket) + ieSize, mic);
	memcpy(out->mic, mic, 16);

	return sizeof(KeyPacket) + ieSize;
}

// Decrypts the key data. Returns the size or 0 on errors.
static u32 decryptKeyData(const Wpa *const wpa, const KeyPacket *const packet, u8 out[384])
{
	const u32 size = getBe16(packet->dataSize);
	if(isTkip(wpa))
	{
		// RC4 with the IV and the KEK as key. The first 256 bytes of the key stream are thrown away.
		if(size == 0 || size > 384) return 0;
		u8 key[32];
		memcpy(key, packet->iv, 16);
		memcpy(&key[16], wpa->kek, 16);
		memcpy(out, packet->data, size);
		rc4Skip(key, sizeof(key), 256, out, size);
		return size;
	}

	if(size < 24 || size - 8 > 384 || !aesUnwrap(wpa->kek, packet->data, size, out)) return 0;
	return size - 8;
}

// Takes the group key out of the key data and checks the element of the AP in message 3.
static WpaResult readKeyData(Wpa *const wpa, const KeyPacket *const packet, const u32 keyInfo, const bool msg3)
{
	u8 data[384];
	const u8 *key = NULL;
	u32 size, keySize = 0;
	bool ieOk = !msg3;
	if(!wpa->rsn.wpa1 || !msg3)
	{
		// Encrypted except for message 3 of WPA1.
		size = decryptKeyData(wpa, packet, data);
		if(size == 0) return WPA_BAD_KEY;
	}
	else
	{
		size = getBe16(packet->dataSize);
		if(size > sizeof(data)) return WPA_BAD_IE;
		memcpy(data, packet->data, size);
	}

	if(wpa->rsn.wpa1 && !msg3)
	{
		// Only the key.
		key = data;
		keySize = (wpa->rsn.groupCipher == WPA_CIPHER_TKIP ? 32 : 16);
		if(size < keySize) return WPA_BAD_KEY;
		wpa->groupKeyIndex = (keyInfo & KEY_INFO_INDEX)>>4;
	}
	else
	{
		u32 pos = 0;
		while(pos + 2 <= size)
		{
			const u8 *const ie = &data[pos];
			const u32 ieSize = ie[1];
			if(ieSize == 0 || ieSize > size - pos - 2) break; // Padding.

			if(msg3 && (ie[0] == IE_RSN ? !wpa->rsn.wpa1 : wpa->rsn.wpa1 && isWpa1Ie(ie)))
			{
				// Must be the same as in the beacon. Prevents attacks on the security settings.
				ieOk = ieSize + 2 <= WPA_MAX_IE_SIZE && memcmp(ie, wpa->apIe, ieSize + 2) == 0;
				if(!ieOk) return WPA_BAD_IE;
			}
			else if(!wpa->rsn.wpa1 && ie[0] == IE_VENDOR && ieSize > 6 && memcmp(ie + 2, g_rsnOui, 3) == 0 && ie[5] == 1)
			{
				// Type (4), key index, reserved, key.
				key = ie + 8;
				keySize = ieSize - 6;
				wpa->groupKeyIndex = ie[6] & 3u;
			}

			pos += 2 + ieSize;
		}
	}

	if(!ieOk) return WPA_BAD_IE;
	if(wpa->rsn.wpa1 && msg3) return WPA_NEW_KEYS; // The group key comes later.
	if(key == NULL || keySize != (wpa->rsn.groupCipher == WPA_CIPHER_TKIP ? 32 : 16)) return WPA_BAD_KEY;

	// Setting the same key again would reset the packet numbers and allow replay attacks.
	wpa->newGroupKey = wpa->groupKeySize != keySize || memcmp(wpa->groupKey, key, keySize) != 0;
	memcpy(wpa->groupKey, key, keySize);
	memcpy(wpa->groupKeyRsc, packet->rsc, 8);
	wpa->groupKeySize = keySize;

	return WPA_NEW_KEYS;
}

WpaResult wpaHandle(Wpa *const wpa, const u8 *const packetData, const u32 size,
                    u8 reply[WPA_MAX_REPLY_SIZE], u32 *const replySize)
{
	wpa->newPairwiseKey = false;
	wpa->newGroupKey    = false;
	*replySize          = 0;

	const bool wpa1 = wpa->rsn.wpa1;
	const KeyPacket *const packet = (const KeyPacket*)packetData;
	if(size < sizeof(KeyPacket) || packet->type != EAPOL_TYPE_KEY ||
	   packet->descriptor != (wpa1 ? DESCRIPTOR_WPA1 : DESCRIPTOR_RSN)) return WPA_IGNORED;

	const u32 packetSize = getBe16(packet->size) + 4;
	if(packetSize > size || packetSize < sizeof(KeyPacket) ||
	   getBe16(packet->dataSize) > packetSize - sizeof(KeyPacket)) return WPA_IGNORED;

	const u32 keyInfo = getBe16(packet->keyInfo);
	if((keyInfo & KEY_INFO_VERSION) != (isTkip(wpa) ? KEY_VERSION_TKIP : KEY_VERSION_AES) ||
	   (keyInfo & KEY_INFO_ACK) == 0 || (keyInfo & (KEY_INFO_ERROR | KEY_INFO_REQUEST)) != 0) return WPA_IGNORED;

	// Message 1: Nonce of the AP. Not signed.
	if((keyInfo & KEY_INFO_MIC) == 0)
	{
		if((keyInfo & KEY_INFO_PAIRWISE) == 0 || wpa->connected) return WPA_IGNORED;

		memcpy(wpa->apNonce, packet->nonce, 32);
		makePtk(wpa);
		*replySize = makeReply(wpa, packet, KEY_INFO_PAIRWISE, wpa->ownNonce, wpa->ownIe, reply);
		return WPA_SEND_REPLY;
	}

	if(!wpa->havePtk || !micValid(wpa, packet, packetSize)) return WPA_IGNORED;
	if(wpa->haveReplay && memcmp(packet->replayCounter, wpa->replayCounter, 8) <= 0) return WPA_IGNORED;

	if(keyInfo & KEY_INFO_PAIRWISE)
	{
		// Message 3: Confirms the nonce. With RSN it also has the group key.
		const u32 needed = (wpa1 ? 0 : KEY_INFO_SECURE | KEY_INFO_ENCRYPTED);
		if((keyInfo & needed) != needed || (keyInfo & KEY_INFO_INSTALL) == 0 ||
		   memcmp(packet->nonce, wpa->apNonce, 32) != 0) return WPA_IGNORED;

		const WpaResult res = readKeyData(wpa, packet, keyInfo, true);
		if(res != WPA_NEW_KEYS) return res;

		// The AP repeats this message if it didn't get our reply. Don't set the same key again.
		wpa->newPairwiseKey = !wpa->connected;
		wpa->connected      = true;
		*replySize = makeReply(wpa, packet, KEY_INFO_PAIRWISE | (keyInfo & KEY_INFO_SECURE), NULL, NULL, reply);
	}
	else
	{
		// Group key message 1. Right after the 4-way handshake with WPA1. The AP changes the group key from time to time.
		const u32 needed = KEY_INFO_SECURE | (wpa1 ? 0 : KEY_INFO_ENCRYPTED);
		if(!wpa->connected || (keyInfo & needed) != needed) return WPA_IGNORED;

		const WpaResult res = readKeyData(wpa, packet, keyInfo, false);
		if(res != WPA_NEW_KEYS) return res;
		*replySize = makeReply(wpa, packet, KEY_INFO_SECURE | (wpa1 ? keyInfo & KEY_INFO_INDEX : 0), NULL, NULL, reply);
	}

	memcpy(wpa->replayCounter, packet->replayCounter, 8);
	wpa->haveReplay = true;

	return WPA_NEW_KEYS;
}
