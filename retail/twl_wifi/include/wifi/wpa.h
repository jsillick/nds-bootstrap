#pragma once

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

#include "types.h"


#ifdef __cplusplus
extern "C"
{
#endif

// WPA2-PSK and WPA-PSK (WPA1) key exchange (4-way and group key handshake) from the view of a client.
// No hardware access so it can be tested on a PC.
#define WPA_MAX_IE_SIZE     (64u)
#define WPA_OWN_IE_SIZE     (24u) // Our RSN element has 22 bytes, our WPA1 element 24.
#define WPA_MAX_REPLY_SIZE  (99u + WPA_MAX_IE_SIZE)

// Cipher types. Same values as the WiFi chip uses.
#define WPA_CIPHER_NONE  (1u)
#define WPA_CIPHER_TKIP  (3u)
#define WPA_CIPHER_AES   (4u)

typedef enum
{
	WPA_IGNORED    = 0u, // Not for us, outdated or forged. This is not an error.
	WPA_SEND_REPLY = 1u, // Send the reply.
	WPA_NEW_KEYS   = 2u, // Send the reply and after that set the keys marked as new.
	WPA_BAD_IE     = 3u, // The AP doesn't have the security settings it claimed. Disconnect.
	WPA_BAD_KEY    = 4u  // Missing or invalid group key. Disconnect.
} WpaResult;

typedef struct
{
	bool usable;        // PSK with TKIP or AES and nothing we don't support.
	bool wpa1;          // The old WPA element instead of RSN.
	u8 pairwiseCipher;  // AES if the AP has it, otherwise TKIP.
	u8 groupCipher;
} RsnInfo;

typedef struct
{
	u8 pmk[32];
	u8 ownMac[6];
	u8 apMac[6];
	u8 ownNonce[32];
	u8 apNonce[32];
	u8 ownIe[WPA_MAX_IE_SIZE]; // Including ID and size.
	u8 apIe[WPA_MAX_IE_SIZE];
	RsnInfo rsn;               // From apIe.

	u8 replayCounter[8];
	bool haveReplay;
	bool havePtk;
	bool connected; // The 4-way handshake is done. With WPA1 the group key comes in an extra message after it.

	u8 kck[16];     // Signs messages.
	u8 kek[16];     // Encrypts the group key.

	// Results.
	bool newPairwiseKey;
	bool newGroupKey;
	u8 pairwiseKey[32]; // 16 bytes for AES, 32 for TKIP. As the chip wants it.
	u8 pairwiseKeySize;
	u8 groupKey[32];    // As sent by the AP. For TKIP the chip wants the signature keys swapped.
	u8 groupKeySize;    // 0 until we have one.
	u8 groupKeyIndex;
	u8 groupKeyRsc[8];  // Last used packet number.
} Wpa;


// Parses a RSN element or a WPA1 element (vendor specific), including ID and size.
RsnInfo wpaParseRsn(const u8 *const ie);

// Makes our element (RSN or WPA1) for the settings of the AP.
void wpaMakeRsn(const RsnInfo *const info, u8 ie[WPA_OWN_IE_SIZE]);

// ownNonce must be random for each connection. The elements are including ID and size.
void wpaInit(Wpa *const wpa, const u8 pmk[32], const u8 ownMac[6], const u8 apMac[6],
             const u8 ownNonce[32], const u8 *const ownIe, const u8 *const apIe);

// Handles an EAPOL packet (without ethernet header).
WpaResult wpaHandle(Wpa *const wpa, const u8 *const packet, const u32 size,
                    u8 reply[WPA_MAX_REPLY_SIZE], u32 *const replySize);

// The connection is ready when the 4-way handshake is done and we have a group key.
static inline bool wpaReady(const Wpa *const wpa)
{
	return wpa->connected && wpa->groupKeySize != 0;
}

#ifdef __cplusplus
} // extern "C"
#endif
