/*
 *  Zero-dependency Unicode BiDi (UAX #9 subset) & Arabic Contextual Shaper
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

#include <stdlib.h>
#include <stdint.h>

#include "bidi.h"
#include "text.h"

/* Tokens >= TR_CODE_MIN represent internal styling/control codes, not Unicode. */
#define TR_CODE_MIN 0x70000000u

/* --------------------------------------------------------------------------
 * Arabic Contextual Shaping Tables & Helpers
 * -------------------------------------------------------------------------- */

typedef struct arabic_form {
  uint32_t cp;
  uint32_t iso;
  uint32_t fin;
  uint32_t ini;
  uint32_t med;
} arabic_form_t;

/*
 * Standard Arabic (U+0621..U+064A) and Persian/Urdu/Kurdish extensions mapped
 * to Arabic Presentation Forms-A/B. A value of 0 indicates that the form does
 * not exist (right-joining letters lack initial/medial forms).
 */
static const arabic_form_t arabic_forms[] = {
  { 0x0621, 0xFE80, 0x0000, 0x0000, 0x0000 }, /* HAMZA */
  { 0x0622, 0xFE81, 0xFE82, 0x0000, 0x0000 }, /* ALEF WITH MADDA ABOVE */
  { 0x0623, 0xFE83, 0xFE84, 0x0000, 0x0000 }, /* ALEF WITH HAMZA ABOVE */
  { 0x0624, 0xFE85, 0xFE86, 0x0000, 0x0000 }, /* WAW WITH HAMZA ABOVE */
  { 0x0625, 0xFE87, 0xFE88, 0x0000, 0x0000 }, /* ALEF WITH HAMZA BELOW */
  { 0x0626, 0xFE89, 0xFE8A, 0xFE8B, 0xFE8C }, /* YEH WITH HAMZA ABOVE */
  { 0x0627, 0xFE8D, 0xFE8E, 0x0000, 0x0000 }, /* ALEF */
  { 0x0628, 0xFE8F, 0xFE90, 0xFE91, 0xFE92 }, /* BEH */
  { 0x0629, 0xFE93, 0xFE94, 0x0000, 0x0000 }, /* TEH MARBUTA */
  { 0x062A, 0xFE95, 0xFE96, 0xFE97, 0xFE98 }, /* TEH */
  { 0x062B, 0xFE99, 0xFE9A, 0xFE9B, 0xFE9C }, /* THEH */
  { 0x062C, 0xFE9D, 0xFE9E, 0xFE9F, 0xFEA0 }, /* JEEM */
  { 0x062D, 0xFEA1, 0xFEA2, 0xFEA3, 0xFEA4 }, /* HAH */
  { 0x062E, 0xFEA5, 0xFEA6, 0xFEA7, 0xFEA8 }, /* KHAH */
  { 0x062F, 0xFEA9, 0xFEAA, 0x0000, 0x0000 }, /* DAL */
  { 0x0630, 0xFEAB, 0xFEAC, 0x0000, 0x0000 }, /* THAL */
  { 0x0631, 0xFEAD, 0xFEAE, 0x0000, 0x0000 }, /* REH */
  { 0x0632, 0xFEAF, 0xFEB0, 0x0000, 0x0000 }, /* ZAIN */
  { 0x0633, 0xFEB1, 0xFEB2, 0xFEB3, 0xFEB4 }, /* SEEN */
  { 0x0634, 0xFEB5, 0xFEB6, 0xFEB7, 0xFEB8 }, /* SHEEN */
  { 0x0635, 0xFEB9, 0xFEBA, 0xFEBB, 0xFEBC }, /* SAD */
  { 0x0636, 0xFEBD, 0xFEBE, 0xFEBF, 0xFEC0 }, /* DAD */
  { 0x0637, 0xFEC1, 0xFEC2, 0xFEC3, 0xFEC4 }, /* TAH */
  { 0x0638, 0xFEC5, 0xFEC6, 0xFEC7, 0xFEC8 }, /* ZAH */
  { 0x0639, 0xFEC9, 0xFECA, 0xFECB, 0xFECC }, /* AIN */
  { 0x063A, 0xFECD, 0xFECE, 0xFECF, 0xFED0 }, /* GHAIN */
  { 0x0640, 0x0640, 0x0640, 0x0640, 0x0640 }, /* TATWEEL */
  { 0x0641, 0xFED1, 0xFED2, 0xFED3, 0xFED4 }, /* FEH */
  { 0x0642, 0xFED5, 0xFED6, 0xFED7, 0xFED8 }, /* QAF */
  { 0x0643, 0xFED9, 0xFEDA, 0xFEDB, 0xFEDC }, /* KAF */
  { 0x0644, 0xFEDD, 0xFEDE, 0xFEDF, 0xFEE0 }, /* LAM */
  { 0x0645, 0xFEE1, 0xFEE2, 0xFEE3, 0xFEE4 }, /* MEEM */
  { 0x0646, 0xFEE5, 0xFEE6, 0xFEE7, 0xFEE8 }, /* NOON */
  { 0x0647, 0xFEE9, 0xFEEA, 0xFEEB, 0xFEEC }, /* HEH */
  { 0x0648, 0xFEED, 0xFEEE, 0x0000, 0x0000 }, /* WAW */
  { 0x0649, 0xFEEF, 0xFEF0, 0x0000, 0x0000 }, /* ALEF MAKSURA */
  { 0x064A, 0xFEF1, 0xFEF2, 0xFEF3, 0xFEF4 }, /* YEH */
  /* Extended Arabic-script letters (Persian / Urdu / Kurdish) */
  { 0x067E, 0xFB56, 0xFB57, 0xFB58, 0xFB59 }, /* PEH */
  { 0x0686, 0xFB7A, 0xFB7B, 0xFB7C, 0xFB7D }, /* TCHEH */
  { 0x0698, 0xFB8A, 0xFB8B, 0x0000, 0x0000 }, /* JEH */
  { 0x06A9, 0xFB8E, 0xFB8F, 0xFB90, 0xFB91 }, /* KEHEH */
  { 0x06AF, 0xFB92, 0xFB93, 0xFB94, 0xFB95 }, /* GAF */
  { 0x06C1, 0xFBA6, 0xFBA7, 0xFBA8, 0xFBA9 }, /* HEH GOAL */
  { 0x06CC, 0xFBFC, 0xFBFD, 0xFBFE, 0xFBFF }, /* FARSI YEH */
  { 0x06D2, 0xFBAE, 0xFBAF, 0x0000, 0x0000 }, /* YEH BARREE */
  { 0x06D5, 0x06D5, 0xFEEA, 0x0000, 0x0000 }, /* AE */
};

static const arabic_form_t *
arabic_lookup(uint32_t cp)
{
  size_t n = sizeof(arabic_forms) / sizeof(arabic_forms[0]);
  for(size_t i = 0; i < n; i++) {
    if(arabic_forms[i].cp == cp)
      return &arabic_forms[i];
  }
  return NULL;
}

static int
is_line_break_token(uint32_t cp)
{
  return cp == '\n' || cp == TR_CODE_NEWLINE ||
         cp == TR_CODE_START || cp == TR_CODE_HR;
}

static int
is_arabic_transparent(uint32_t cp)
{
  if(cp >= TR_CODE_MIN && !is_line_break_token(cp))
    return 1;
  /* Arabic tashkeel / harakat and Quranic annotation marks */
  if((cp >= 0x0610 && cp <= 0x061A) ||
     (cp >= 0x064B && cp <= 0x065F) ||
     cp == 0x0670 ||
     (cp >= 0x06D6 && cp <= 0x06DC) ||
     (cp >= 0x06DF && cp <= 0x06E4) ||
     cp == 0x06E7 || cp == 0x06E8 ||
     (cp >= 0x06EA && cp <= 0x06ED))
    return 1;
  return 0;
}

static int
can_join_next(uint32_t cp)
{
  if(cp == 0x200D) /* ZWJ forces joining */
    return 1;
  const arabic_form_t *f = arabic_lookup(cp);
  return f != NULL && f->ini != 0;
}

static int
can_join_prev(uint32_t cp)
{
  if(cp == 0x200D)
    return 1;
  const arabic_form_t *f = arabic_lookup(cp);
  return f != NULL && f->fin != 0;
}

static uint32_t
lam_alif_ligature(uint32_t alif, int joins_prev)
{
  switch(alif) {
  case 0x0622: return joins_prev ? 0xFEF6 : 0xFEF5;
  case 0x0623: return joins_prev ? 0xFEF8 : 0xFEF7;
  case 0x0625: return joins_prev ? 0xFEFA : 0xFEF9;
  case 0x0627: return joins_prev ? 0xFEFC : 0xFEFB;
  default:     return 0;
  }
}

/*
 * Find the next non-transparent token index on the same line, or -1 at EOL.
 */
static int
next_joining_idx(const uint32_t *in, int len, int i)
{
  for(int j = i + 1; j < len; j++) {
    if(is_line_break_token(in[j]))
      return -1;
    if(!is_arabic_transparent(in[j]))
      return j;
  }
  return -1;
}

int
text_has_rtl_or_arabic(const uint32_t *uc, int len)
{
  for(int i = 0; i < len; i++) {
    uint32_t c = uc[i];
    if(c >= TR_CODE_MIN)
      continue;
    if((c >= 0x0590 && c <= 0x08FF) ||
       (c >= 0xFB50 && c <= 0xFDFF) ||
       (c >= 0xFE70 && c <= 0xFEFC) ||
       c == 0x200F || c == 0x202B || c == 0x202E || c == 0x2067)
      return 1;
  }
  return 0;
}

int
text_arabic_shape(const uint32_t *in, int len, uint32_t *out)
{
  int olen = 0;
  /* Track the most recent logical non-transparent codepoint on the current line. */
  uint32_t prev_cp = 0;

  for(int i = 0; i < len; i++) {
    uint32_t cp = in[i];

    if(is_line_break_token(cp)) {
      prev_cp = 0;
      out[olen++] = cp;
      continue;
    }

    if(is_arabic_transparent(cp)) {
      out[olen++] = cp;
      continue;
    }

    if(cp == 0x200C || cp == 0x200D) {
      /* Apply join-control semantics without emitting invisible control glyphs. */
      prev_cp = cp;
      continue;
    }

    const arabic_form_t *f = arabic_lookup(cp);
    if(f == NULL) {
      prev_cp = cp;
      out[olen++] = cp;
      continue;
    }

    int joins_prev = (f->fin != 0) && can_join_next(prev_cp);

    /* Check mandatory Lam-Alif ligature when Lam (0x0644) precedes an Alif. */
    if(cp == 0x0644) {
      int nj = next_joining_idx(in, len, i);
      if(nj != -1) {
        uint32_t lig = lam_alif_ligature(in[nj], joins_prev);
        if(lig != 0) {
          /* Preserve any transparent marks (e.g. shadda) between Lam and Alif. */
          out[olen++] = lig;
          for(int m = i + 1; m < nj; m++)
            out[olen++] = in[m];
          prev_cp = in[nj]; /* Right-joining: does not join to following letter */
          i = nj;
          continue;
        }
      }
    }

    int nj = next_joining_idx(in, len, i);
    uint32_t next_cp = (nj != -1) ? in[nj] : 0;
    int joins_next = (f->ini != 0) && can_join_prev(next_cp);

    uint32_t shaped;
    if(joins_prev && joins_next && f->med != 0)
      shaped = f->med;
    else if(joins_prev && f->fin != 0)
      shaped = f->fin;
    else if(joins_next && f->ini != 0)
      shaped = f->ini;
    else
      shaped = f->iso;

    prev_cp = cp;
    out[olen++] = shaped;
  }

  return olen;
}

/* --------------------------------------------------------------------------
 * Unicode BiDi Algorithm (UAX #9 P2/P3, W1-W7, N1-N2, I1-I2, L1-L4)
 * -------------------------------------------------------------------------- */

typedef enum {
  BT_L = 0,  /* Strong Left-to-Right */
  BT_R,      /* Strong Right-to-Left */
  BT_AL,     /* Arabic Letter */
  BT_EN,     /* European Number */
  BT_AN,     /* Arabic Number */
  BT_ES,     /* European Number Separator */
  BT_ET,     /* European Number Terminator */
  BT_CS,     /* Common Number Separator */
  BT_NSM,    /* Non-Spacing Mark */
  BT_WS,     /* Whitespace */
  BT_ON      /* Other Neutral */
} bidi_type_t;

static bidi_type_t
classify_bidi(uint32_t cp)
{
  /* Explicit directional marks */
  if(cp == 0x200E)
    return BT_L;
  if(cp == 0x200F)
    return BT_R;

  /* Non-spacing combining marks */
  if((cp >= 0x0300 && cp <= 0x036F) ||
     (cp >= 0x0610 && cp <= 0x061A) ||
     (cp >= 0x064B && cp <= 0x065F) ||
     cp == 0x0670 ||
     (cp >= 0x06D6 && cp <= 0x06DC) ||
     (cp >= 0x06DF && cp <= 0x06E4) ||
     cp == 0x06E7 || cp == 0x06E8 ||
     (cp >= 0x06EA && cp <= 0x06ED))
    return BT_NSM;

  /* Arabic digits & punctuation */
  if((cp >= 0x0660 && cp <= 0x0669) || cp == 0x066B || cp == 0x066C)
    return BT_AN;
  if(cp >= 0x06F0 && cp <= 0x06F9)
    return BT_EN;
  if(cp == 0x066A || cp == 0x0609 || cp == 0x060A)
    return BT_ET;
  if(cp == 0x060C)
    return BT_CS;
  if(cp == 0x061B || cp == 0x061F || cp == 0x06D4 || cp == 0x06DE || cp == 0x06E9)
    return BT_ON;

  /* Arabic letters and presentation forms */
  if((cp >= 0x0600 && cp <= 0x06FF) ||
     (cp >= 0x0750 && cp <= 0x077F) ||
     (cp >= 0x08A0 && cp <= 0x08FF) ||
     (cp >= 0xFB50 && cp <= 0xFDFF) ||
     (cp >= 0xFE70 && cp <= 0xFEFC))
    return BT_AL;

  /* Hebrew and other strong RTL scripts */
  if((cp >= 0x0590 && cp <= 0x05FF) ||
     (cp >= 0x0700 && cp <= 0x074F) ||
     (cp >= 0x0780 && cp <= 0x07FF) ||
     (cp >= 0xFB1D && cp <= 0xFB4F))
    return BT_R;

  /* ASCII / European numbers and separators */
  if(cp >= '0' && cp <= '9')
    return BT_EN;
  if(cp == '+' || cp == '-')
    return BT_ES;
  if(cp == '#' || cp == '$' || cp == '%' || cp == 0x00A2 ||
     cp == 0x00A3 || cp == 0x00A4 || cp == 0x00A5 || cp == 0x00B0 ||
     cp == 0x20AC)
    return BT_ET;
  if(cp == ',' || cp == '.' || cp == ':' || cp == '/' || cp == 0x00A0)
    return BT_CS;

  /* Whitespace */
  if(cp == ' ' || cp == '\t' || cp == 0x3000 ||
     (cp >= 0x2000 && cp <= 0x200A))
    return BT_WS;

  /* Neutral ASCII & general punctuation */
  if((cp >= 0x0021 && cp <= 0x002F) ||
     (cp >= 0x003A && cp <= 0x0040) ||
     (cp >= 0x005B && cp <= 0x0060) ||
     (cp >= 0x007B && cp <= 0x007E) ||
     (cp >= 0x00A1 && cp <= 0x00BF) ||
     (cp >= 0x2010 && cp <= 0x206F))
    return BT_ON;

  return BT_L;
}

static uint32_t
bidi_mirror_char(uint32_t cp)
{
  switch(cp) {
  case '(':    return ')';
  case ')':    return '(';
  case '[':    return ']';
  case ']':    return '[';
  case '{':    return '}';
  case '}':    return '{';
  case '<':    return '>';
  case '>':    return '<';
  case 0x00AB: return 0x00BB; /* « -> » */
  case 0x00BB: return 0x00AB; /* » -> « */
  case 0x2039: return 0x203A; /* ‹ -> › */
  case 0x203A: return 0x2039; /* › -> ‹ */
  default:     return cp;
  }
}

static int
bidi_bracket_pair_id(uint32_t cp, int *is_open)
{
  switch(cp) {
  case '(':    *is_open = 1; return 1;
  case ')':    *is_open = 0; return 1;
  case '[':    *is_open = 1; return 2;
  case ']':    *is_open = 0; return 2;
  case '{':    *is_open = 1; return 3;
  case '}':    *is_open = 0; return 3;
  case 0x00AB: *is_open = 1; return 4;
  case 0x00BB: *is_open = 0; return 4;
  case 0x2039: *is_open = 1; return 5;
  case 0x203A: *is_open = 0; return 5;
  default:     return 0;
  }
}

/*
 * Resolve paired brackets per Unicode UAX #9 Rule N0 so opening and closing
 * delimiters around an embedded run (e.g. "H.264 [Level 4.2]") always share
 * the same resolved directional type instead of splitting across N1/N2.
 */
static void
resolve_paired_brackets(const uint32_t *codes, uint8_t *types, int len,
                        bidi_type_t emb_dir)
{
  typedef struct {
    int idx;
    int pair_id;
  } bstack_entry_t;

  bstack_entry_t stack[64];
  int sp = 0;
  bidi_type_t opp_dir = (emb_dir == BT_L) ? BT_R : BT_L;

  for(int i = 0; i < len; i++) {
    int is_open = 0;
    int pid = bidi_bracket_pair_id(codes[i], &is_open);
    if(pid == 0 || types[i] != BT_ON)
      continue;

    if(is_open) {
      if(sp < 64) {
        stack[sp].idx = i;
        stack[sp].pair_id = pid;
        sp++;
      }
      continue;
    }

    int match = -1;
    for(int s = sp - 1; s >= 0; s--) {
      if(stack[s].pair_id == pid) {
        match = s;
        break;
      }
    }
    if(match < 0)
      continue;

    int open_idx = stack[match].idx;
    sp = match; /* Pop matched entry and any unmatched inner openers */

    int has_emb = 0;
    int has_opp = 0;
    for(int k = open_idx + 1; k < i; k++) {
      bidi_type_t t = (bidi_type_t)types[k];
      if(t == BT_EN || t == BT_AN)
        t = BT_R;
      if(t == emb_dir)
        has_emb = 1;
      else if(t == opp_dir)
        has_opp = 1;
    }

    bidi_type_t resolved = BT_ON;
    if(has_emb) {
      resolved = emb_dir;
    } else if(has_opp) {
      bidi_type_t ctx = emb_dir;
      for(int k = open_idx - 1; k >= 0; k--) {
        bidi_type_t t = (bidi_type_t)types[k];
        if(t == BT_EN || t == BT_AN)
          t = BT_R;
        if(t == BT_L || t == BT_R) {
          ctx = t;
          break;
        }
      }
      resolved = (ctx == opp_dir) ? opp_dir : emb_dir;
    }

    if(resolved != BT_ON) {
      types[open_idx] = (uint8_t)resolved;
      types[i] = (uint8_t)resolved;
    }
  }
}

int
text_bidi_base_dir(const uint32_t *uc, int len)
{
  for(int i = 0; i < len; i++) {
    if(uc[i] >= TR_CODE_MIN)
      continue;
    bidi_type_t bt = classify_bidi(uc[i]);
    if(bt == BT_AL || bt == BT_R)
      return 1;
    if(bt == BT_L)
      return 0;
  }
  return 0;
}

static void
reverse_int_range(int *arr, int lo, int hi)
{
  while(lo < hi) {
    int tmp = arr[lo];
    arr[lo] = arr[hi];
    arr[hi] = tmp;
    lo++;
    hi--;
  }
}

int
text_bidi_reorder_indices(const uint32_t *codes, int len, int base_level,
                          int *order, uint32_t *mirrored_codes)
{
  for(int i = 0; i < len; i++) {
    order[i] = i;
    mirrored_codes[i] = codes[i];
  }

  if(len <= 0)
    return 0;

  /* Fast check: if base is LTR and no RTL codepoints exist on this line, bail out. */
  int has_rtl = (base_level & 1) != 0;
  if(!has_rtl) {
    for(int i = 0; i < len; i++) {
      bidi_type_t bt = classify_bidi(codes[i]);
      if(bt == BT_AL || bt == BT_R) {
        has_rtl = 1;
        break;
      }
    }
    if(!has_rtl)
      return 0;
  }

  uint8_t stack_types[256];
  uint8_t stack_orig_types[256];
  uint8_t stack_levels[256];
  uint8_t *types = (len <= 256) ? stack_types : malloc((size_t)len);
  uint8_t *orig_types = (len <= 256) ? stack_orig_types : malloc((size_t)len);
  uint8_t *levels = (len <= 256) ? stack_levels : malloc((size_t)len);
  if(!types || !orig_types || !levels) {
    if(types != stack_types) free(types);
    if(orig_types != stack_orig_types) free(orig_types);
    if(levels != stack_levels) free(levels);
    return 0;
  }

  bidi_type_t sor = (base_level & 1) ? BT_R : BT_L;
  bidi_type_t eor = sor;

  for(int i = 0; i < len; i++) {
    bidi_type_t bt = classify_bidi(codes[i]);
    types[i] = (uint8_t)bt;
    orig_types[i] = (uint8_t)bt;
  }

  /* W1: NSM takes the type of the preceding character (or sor at index 0). */
  for(int i = 0; i < len; i++) {
    if(types[i] == BT_NSM)
      types[i] = (i == 0) ? (uint8_t)sor : types[i - 1];
  }

  /* W2: EN following strong AL becomes AN. */
  bidi_type_t last_strong = sor;
  for(int i = 0; i < len; i++) {
    if(types[i] == BT_L || types[i] == BT_R || types[i] == BT_AL) {
      last_strong = (bidi_type_t)types[i];
    } else if(types[i] == BT_EN && last_strong == BT_AL) {
      types[i] = BT_AN;
    }
  }

  /* W3: All remaining AL become R. */
  for(int i = 0; i < len; i++) {
    if(types[i] == BT_AL)
      types[i] = BT_R;
  }

  /* W4: Single ES between ENs -> EN; single CS between identical EN/AN -> EN/AN. */
  for(int i = 1; i + 1 < len; i++) {
    if(types[i] == BT_ES && types[i - 1] == BT_EN && types[i + 1] == BT_EN) {
      types[i] = BT_EN;
    } else if(types[i] == BT_CS) {
      if(types[i - 1] == BT_EN && types[i + 1] == BT_EN)
        types[i] = BT_EN;
      else if(types[i - 1] == BT_AN && types[i + 1] == BT_AN)
        types[i] = BT_AN;
    }
  }

  /* W5: Sequences of ET adjacent to EN become EN. */
  for(int i = 0; i < len; i++) {
    if(types[i] != BT_ET)
      continue;
    int j = i;
    while(j + 1 < len && types[j + 1] == BT_ET)
      j++;
    int adj_en = (i > 0 && types[i - 1] == BT_EN) ||
                 (j + 1 < len && types[j + 1] == BT_EN);
    if(adj_en) {
      for(int k = i; k <= j; k++)
        types[k] = BT_EN;
    }
    i = j;
  }

  /* W6: Remaining separators and terminators become ON. */
  for(int i = 0; i < len; i++) {
    if(types[i] == BT_ES || types[i] == BT_ET || types[i] == BT_CS)
      types[i] = BT_ON;
  }

  /* W7: EN preceded by strong L (or sor == L) becomes L. */
  last_strong = sor;
  for(int i = 0; i < len; i++) {
    if(types[i] == BT_L || types[i] == BT_R)
      last_strong = (bidi_type_t)types[i];
    else if(types[i] == BT_EN && last_strong == BT_L)
      types[i] = BT_L;
  }

  /* N0: Resolve paired brackets before general neutral resolution. */
  resolve_paired_brackets(codes, types, len, sor);

  /* N1 & N2: Resolve runs of neutrals (WS, ON). EN/AN act as R for neutrals. */
  for(int i = 0; i < len; i++) {
    if(types[i] != BT_WS && types[i] != BT_ON)
      continue;
    int j = i;
    while(j + 1 < len && (types[j + 1] == BT_WS || types[j + 1] == BT_ON))
      j++;

    bidi_type_t left_t = (i == 0) ? sor : (bidi_type_t)types[i - 1];
    bidi_type_t right_t = (j + 1 >= len) ? eor : (bidi_type_t)types[j + 1];
    if(left_t == BT_EN || left_t == BT_AN) left_t = BT_R;
    if(right_t == BT_EN || right_t == BT_AN) right_t = BT_R;

    bidi_type_t resolved = (left_t == right_t) ? left_t : sor;
    for(int k = i; k <= j; k++)
      types[k] = (uint8_t)resolved;
    i = j;
  }

  /* I1 & I2: Assign implicit embedding levels. */
  uint8_t max_level = (uint8_t)base_level;
  for(int i = 0; i < len; i++) {
    uint8_t lvl = (uint8_t)base_level;
    if((base_level & 1) == 0) {
      if(types[i] == BT_R)
        lvl = (uint8_t)(base_level + 1);
      else if(types[i] == BT_AN || types[i] == BT_EN)
        lvl = (uint8_t)(base_level + 2);
    } else {
      if(types[i] == BT_L || types[i] == BT_AN || types[i] == BT_EN)
        lvl = (uint8_t)(base_level + 1);
    }
    levels[i] = lvl;
    if(lvl > max_level)
      max_level = lvl;
  }

  /* L1: Reset trailing whitespace at end of line to base_level. */
  for(int i = len - 1; i >= 0 && orig_types[i] == BT_WS; i--)
    levels[i] = (uint8_t)base_level;

  /* L2: Reverse contiguous runs for each level from max_level down to 1. */
  for(int lvl = max_level; lvl >= 1; lvl--) {
    int i = 0;
    while(i < len) {
      if(levels[i] < lvl) {
        i++;
        continue;
      }
      int j = i;
      while(j + 1 < len && levels[j + 1] >= lvl)
        j++;
      reverse_int_range(order, i, j);
      i = j + 1;
    }
  }

  /*
   * Keep combining non-spacing marks (e.g. Arabic harakat) visually after
   * their base character so FreeType zero-advance accents with negative left
   * bearing overlay the intended base glyph rather than the next neighbor.
   */
  for(int v = 0; v < len; v++) {
    int idx = order[v];
    if(orig_types[idx] != BT_NSM || (levels[idx] & 1) == 0)
      continue;
    int end = v;
    while(end + 1 < len && orig_types[order[end + 1]] == BT_NSM)
      end++;
    if(end + 1 < len && (levels[order[end + 1]] & 1) == 1) {
      int base_idx = order[end + 1];
      for(int k = end + 1; k > v; k--)
        order[k] = order[k - 1];
      order[v] = base_idx;
      v = end + 1;
    }
  }

  /* L4: Mirror paired brackets/guillemets when rendered at an odd level. */
  for(int v = 0; v < len; v++) {
    int idx = order[v];
    uint32_t c = codes[idx];
    if(levels[idx] & 1)
      c = bidi_mirror_char(c);
    mirrored_codes[v] = c;
  }

  if(types != stack_types) free(types);
  if(orig_types != stack_orig_types) free(orig_types);
  if(levels != stack_levels) free(levels);
  return 1;
}
