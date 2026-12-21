// SPDX-License-Identifier: GPL-3.0-or-later AND MIT
// Parts are based on DSiWifi under the MIT License (LICENSES/MIT.txt):
// SPDX-FileCopyrightText: 2021 Max Thomas (DSiWifi, https://maxthomas.dev)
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
#include "wifi/ar6k_boot.h"
#include "wifi/ar6k_sdio.h"
#include "platform.h"


// Function 1 registers.
#define REG_MBOX0             (0x0FFu) // Last byte of the mailbox 0 window.
#define REG_ERROR_INT_STATUS  (0x402u)
#define REG_LOOKAHEAD_VALID   (0x405u)
#define REG_BMI_CREDITS       (0x450u) // Reading decrements the counter.

#define ERROR_INT_TX_OVERFLOW (1u)

// Boot ROM commands.
#define BMI_DONE              (1u)
#define BMI_WRITE_MEMORY      (3u)
#define BMI_EXECUTE           (4u)
#define BMI_READ_SOC_REG      (6u)
#define BMI_WRITE_SOC_REG     (7u)
#define BMI_GET_TARGET_ID     (8u)
#define BMI_LZ_STREAM_START   (13u)
#define BMI_LZ_DATA           (14u)
#define BMI_MAX_DATA          (500u)

// Chip internal registers.
#define SOC_RESET_CONTROL     (0x4000u)
#define SOC_CPU_CLOCK         (0x4020u)
#define SOC_CLOCK_CONTROL     (0x4028u)
#define SOC_RESET_CAUSE       (0x40C0u)
#define SOC_SYSTEM_SLEEP      (0x40C4u)
#define SOC_CHIP_ID           (0x40ECu)
#define SOC_LOCAL_SCRATCH0    (0x180C0u)

#define RESET_COLD            (1u<<8)

// Host interest area offsets.
#define HI_APP_HOST_INTEREST  (0x00u) // HTC protocol version.
#define HI_OPTION_FLAG        (0x10u)
#define HI_DSET_LIST_HEAD     (0x18u)
#define HI_BOARD_DATA         (0x54u)
#define HI_BOARD_DATA_INITED  (0x58u)
#define HI_MBOX_IO_BLOCK_SIZE (0x6Cu)
#define HI_MBOX_YIELD_LIMIT   (0x74u)

#define BOARD_VERSION         (0x10u) // Offset in the board data.

#define CHIP_ID_AR6002        (0x02000001u)



#define TRY(expr)  do {const u32 tryRes = (expr); if(tryRes != 0) return tryRes;} while(0)



// Waits until the register is not 0 (after masking).
static u32 waitReg(const u32 reg, const u8 mask)
{
	const u32 start = getMs();
	while(getMs() - start < 2000)
	{
		u8 val;
		TRY(AR6K_read8(1, reg, &val));
		if(val & mask) return 0;

		coPoll();
	}

	return AR6K_ERR_TIMEOUT;
}

static u32 mboxWrite(const void *const data, const u32 size)
{
	const u8 *const data8 = (const u8*)data;
	for(u32 i = 0; i < size; i++) TRY(AR6K_write8(1, REG_MBOX0, data8[i]));

	return 0;
}

u32 AR6K_mboxRead32(u32 *const out)
{
	// The bit means at least 4 bytes are available so only check once per word.
	TRY(waitReg(REG_LOOKAHEAD_VALID, 1));

	u32 val = 0;
	for(u32 i = 0; i < 4; i++)
	{
		u8 tmp;
		TRY(AR6K_read8(1, REG_MBOX0, &tmp));
		val |= (u32)tmp<<(8 * i);
	}
	*out = val;

	return 0;
}

static u32 bmiCmd(const u32 *const cmd, const u32 words, const void *const data, const u32 size)
{
	// The boot ROM grants a credit when it's ready for a command.
	TRY(waitReg(REG_BMI_CREDITS, 0xFF));
	TRY(mboxWrite(cmd, words * 4));
	TRY(mboxWrite(data, size));

	u8 err;
	TRY(AR6K_read8(1, REG_ERROR_INT_STATUS, &err));
	return (err & ERROR_INT_TX_OVERFLOW ? AR6K_ERR_OVERFLOW : 0);
}

u32 AR6K_bmiGetTargetId(u32 *const version, u32 *const type)
{
	const u32 cmd = BMI_GET_TARGET_ID;
	TRY(bmiCmd(&cmd, 1, NULL, 0));

	*type = 0;
	TRY(AR6K_mboxRead32(version));
	if(*version != 0xFFFFFFFFu) return 0;

	// Extended format: Size (including itself), version, type.
	u32 size;
	TRY(AR6K_mboxRead32(&size));
	TRY(AR6K_mboxRead32(version));
	return AR6K_mboxRead32(type);
}

static u32 bmiWriteMem(u32 addr, const u8 *data, u32 size)
{
	while(size > 0)
	{
		const u32 chunk = (size > BMI_MAX_DATA ? BMI_MAX_DATA : size);
		const u32 cmd[3] = {BMI_WRITE_MEMORY, addr, chunk};
		TRY(bmiCmd(cmd, 3, data, chunk));

		addr += chunk;
		data += chunk;
		size -= chunk;
	}

	return 0;
}

static u32 bmiWriteMem32(const u32 addr, const u32 val)
{
	return bmiWriteMem(addr, (const u8*)&val, 4);
}

static u32 bmiWriteReg(const u32 addr, const u32 val)
{
	const u32 cmd[3] = {BMI_WRITE_SOC_REG, addr, val};
	return bmiCmd(cmd, 3, NULL, 0);
}

static u32 bmiSetRegBits(const u32 addr, const u32 bits)
{
	const u32 cmd[2] = {BMI_READ_SOC_REG, addr};
	u32 val;
	TRY(bmiCmd(cmd, 2, NULL, 0));
	TRY(AR6K_mboxRead32(&val));
	return bmiWriteReg(addr, val | bits);
}


// Same steps as calico (devkitPro) and DSiWifi (Max Thomas).
// Restarts what is in the RAM of the chip.
static u32 g_hostInterest = 0x520000u;

u32 AR6K_hostInterest(void)
{
	return g_hostInterest;
}

static u32 restart(void)
{
	u32 chipId;
	TRY(AR6K_diagRead32(SOC_CHIP_ID, &chipId));
	g_hostInterest = (chipId == CHIP_ID_AR6002 ? 0x500400u : 0x520000u);

	// Back to the boot ROM. The RAM keeps its contents.
	TRY(AR6K_diagWrite32(SOC_RESET_CONTROL, RESET_COLD));
	TIMER_sleepMs(8);
	u32 cause;
	TRY(AR6K_diagRead32(SOC_RESET_CAUSE, &cause));
	if((cause & 7u) != 2) return AR6K_ERR_RESET;

	u32 version, type;
	TRY(AR6K_bmiGetTargetId(&version, &type));

	TRY(bmiWriteMem32(AR6K_HOST_INTEREST + HI_APP_HOST_INTEREST, 2));
	TRY(bmiSetRegBits(SOC_LOCAL_SCRATCH0, 1u<<3));
	TRY(bmiSetRegBits(SOC_SYSTEM_SLEEP, 1));
	TRY(bmiWriteReg(SOC_CLOCK_CONTROL, 5));
	TRY(bmiWriteReg(SOC_CPU_CLOCK, 0));


	TRY(bmiWriteMem32(AR6K_HOST_INTEREST + HI_MBOX_IO_BLOCK_SIZE, AR6K_BLOCK_SIZE));
	TRY(bmiWriteMem32(AR6K_HOST_INTEREST + HI_MBOX_YIELD_LIMIT, 0x63));

	const u32 cmd = BMI_DONE;
	TRY(bmiCmd(&cmd, 1, NULL, 0));

	coBlock(false);
	const u32 start = getMs();
	while(1)
	{
		u32 ready;
		TRY(AR6K_diagRead32(AR6K_HOST_INTEREST + HI_BOARD_DATA_INITED, &ready));
		if(ready != 0) break;
		if(getMs() - start > 3000) return AR6K_ERR_NO_FW; // Most likely the firmware isn't there anymore.

		TIMER_sleepMs(1);
	}

	// The board data of the AR6002 has another format.
	if(chipId == CHIP_ID_AR6002) return 0;
	u32 boardData, boardVersion;
	TRY(AR6K_diagRead32(AR6K_HOST_INTEREST + HI_BOARD_DATA, &boardData));
	TRY(AR6K_diagRead32(boardData + BOARD_VERSION, &boardVersion));
	return (boardVersion>>24 == 0x60 ? 0 : AR6K_ERR_BOARD);
}

u32 AR6K_restartFirmware(void)
{
	// Only restarts the firmware that the 3DS side (or on a DSi its launcher or Unlaunch) has left in the chip's RAM. AR6K_powerOn() and AR6K_sdioInit() don't
	// damage it, and in DS mode AR6K_powerOn() first takes the chip back from the radio of the DS, which doesn't touch the
	// RAM either. There is no copy of the firmware in our memory to upload instead: It would cost up to 64 KB of RAM.
	return restart();
}
