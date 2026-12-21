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

// Firmware start through the boot ROM (BMI). Returns the same errors as
// ar6k_sdio.h or one of these.
#define AR6K_ERR_OVERFLOW  (4u) // The chip didn't empty the mailbox fast enough.
#define AR6K_ERR_RESET     (5u) // The chip didn't restart.
#define AR6K_ERR_BOARD     (6u) // The board data is invalid.
#define AR6K_ERR_NO_FW     (16u) // The firmware in the chip's RAM didn't start. Only restarting DS mode helps.

// Chip RAM with parameters shared between the firmware and us. 0x500400 on the AR6002 of older DSi, 0x520000 on the
// AR6013/AR6014 of newer DSi and the 3DS. Valid after AR6K_restartFirmware() has read the chip ID.
#define AR6K_HOST_INTEREST  (AR6K_hostInterest())
u32 AR6K_hostInterest(void);



// Reads 4 bytes from the mailbox.
u32 AR6K_mboxRead32(u32 *const out);

// Asks the boot ROM for the chip version. Only before the firmware is started.
u32 AR6K_bmiGetTargetId(u32 *const version, u32 *const type);

// Restarts the firmware that the 3DS system left in the chip's RAM. We never upload a firmware ourselves.
// Function 1 must be enabled.
u32 AR6K_restartFirmware(void);

#ifdef __cplusplus
} // extern "C"
#endif
