/*  Pcsx - Pc Psx Emulator
 *  Copyright (C) 1999-2016  Pcsx Team
 *
 *  This program is free software; you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation; either version 2 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program; if not, see <http://www.gnu.org/licenses>.
 */

#ifndef __GTE_DIVIDER_H__
#define __GTE_DIVIDER_H__

/* Same PS1 reciprocal refinement as gte_divider.c (smf, BSD-3-Clause).
 * Keep a single table, but let projection use the quotient directly. */
extern const u8 gte_divider_tab[257];

static inline u32 DIVIDE(u16 numerator, u16 denominator)
{
	if (numerator < (denominator * 2)) {
		int shift = __builtin_clz(denominator) - 16;

		int r1 = (denominator << shift) & 0x7fff;
		int r2 = gte_divider_tab[(r1 + 0x40) >> 7] + 0x101;
		int r3 = ((0x80 - r2 * (r1 + 0x8000)) >> 8) & 0x1ffff;
		u32 reciprocal = (r2 * r3 + 0x80) >> 8;

		return ((u64)reciprocal * (numerator << shift) + 0x8000) >> 16;
	}

	return 0xffffffff;
}

#endif /* __GTE_DIVIDER_H__ */
