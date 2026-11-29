/*
 *  Copyright (C) 2026 PS3-Movian-Next Contributors
 *
 *  This program is free software: you can redistribute it and/or modify
 *  it under the terms of the GNU General Public License as published by
 *  the Free Software Foundation, either version 3 of the License, or
 *  (at your option) any later version.
 *
 *  This program is distributed in the hope that it will be useful,
 *  but WITHOUT ANY WARRANTY; without even the implied warranty of
 *  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 *  GNU General Public License for more details.
 *
 *  You should have received a copy of the GNU General Public License
 *  along with this program.  If not, see <http://www.gnu.org/licenses/>.
 */

#pragma once

#include <stdint.h>

/**
 * Scan a token/codepoint buffer (which may contain TR_CODE_* entries >= 0x70000000)
 * and return 1 if any character belongs to an RTL script, Arabic block,
 * Arabic Presentation Forms, or explicit RTL/BiDi control codepoints.
 * Returns 0 when the buffer is purely LTR (fast path).
 */
int text_has_rtl_or_arabic(const uint32_t *uc, int len);

/**
 * Perform logical-order Arabic contextual shaping on a Unicode + TR_CODE_* stream.
 * Maps nominal U+06xx letters (including Persian/Urdu/Kurdish extensions and
 * mandatory Lam-Alif ligatures) to Arabic Presentation Forms-A/B glyphs while
 * skipping transparent combining marks and preserving TR_CODE_* control tokens.
 *
 * Output buffer `out` must have space for at least `len` uint32_t elements.
 * Returns the resulting length (<= len).
 */
int text_arabic_shape(const uint32_t *in, int len, uint32_t *out);

/**
 * Determine the base paragraph direction according to Unicode UAX #9 (P2/P3)
 * by locating the first strong directional codepoint in `uc[0..len-1]`.
 * Tokens >= 0x70000000 are ignored.
 *
 * Returns 1 for RTL (R / AL) and 0 for LTR (L or no strong characters).
 */
int text_bidi_base_dir(const uint32_t *uc, int len);

/**
 * Compute visual left-to-right display order for a single wrapped line of
 * `len` printable Unicode codepoints using UAX #9 (W1-W7, N1-N2, I1-I2, L1-L4).
 *
 * On output:
 * - `order[v]` holds the logical index (0..len-1) placed at visual column `v`.
 * - `mirrored_codes[v]` holds the codepoint after L4 BiDi bracket mirroring.
 *
 * Returns 1 if reordering or mirroring was applied (or base_level == 1),
 * or 0 if the line remained strictly left-to-right with no changes.
 */
int text_bidi_reorder_indices(const uint32_t *codes, int len, int base_level,
                              int *order, uint32_t *mirrored_codes);
