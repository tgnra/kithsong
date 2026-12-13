#include "util/text.h"

#include <stdlib.h>
#include <string.h>

/* Base letters for U+00C0..U+00FF; '\0' is punctuation (× and ÷). */
static const char k_latin1[] = "aaaaaaaceeeeiiiidnooooo\0ouuuuyts"
                               "aaaaaaaceeeeiiiidnooooo\0ouuuuyty";

/* Base letters for U+0100..U+017F (Latin Extended-A). */
static const char k_latin_ext_a[] = "aaaaaaccccccccddddeeeeeeeeeegggggggghhhhiiiiiiiiiiiijj"
                                    "kkkllllllllllnnnnnnnnnoooooooorrrrrrsssssssstttttt"
                                    "uuuuuuuuuuuuwwyyyzzzzzzs";
_Static_assert(sizeof k_latin_ext_a == 0x80 + 1, "one letter per code point");

static char *put_utf8(char *p, uint32_t c) {
  if (c < 0x80) {
    *p++ = (char)c;
  } else if (c < 0x800) {
    *p++ = (char)(0xC0 | c >> 6);
    *p++ = (char)(0x80 | (c & 0x3F));
  } else if (c < 0x10000) {
    *p++ = (char)(0xE0 | c >> 12);
    *p++ = (char)(0x80 | (c >> 6 & 0x3F));
    *p++ = (char)(0x80 | (c & 0x3F));
  } else {
    *p++ = (char)(0xF0 | (c >> 18 & 0x07));
    *p++ = (char)(0x80 | (c >> 12 & 0x3F));
    *p++ = (char)(0x80 | (c >> 6 & 0x3F));
    *p++ = (char)(0x80 | (c & 0x3F));
  }
  return p;
}

char *mc_name_key(const char *name) {
  if (!name) return NULL;
  /* At most 4 bytes come of each byte: "&" is the longest, and a code point keeps its size
   * or shrinks, but for a broken sequence read as one. */
  char *key = malloc(strlen(name) * 4 + 4);
  if (!key) return NULL;
  char *p = key;
  int gap = 0;
  for (const unsigned char *s = (const unsigned char *)name; *s;) {
    uint32_t out[3];
    int n = mc_text_fold(mc_utf8_next(&s), out);
    if (n == MC_FOLD_DROP) continue;
    if (n < 0) {
      gap = 1;
      continue;
    }
    if (gap && p > key) *p++ = ' ';
    gap = 0;
    for (int i = 0; i < n; i++) p = put_utf8(p, out[i]);
  }
  *p = '\0';
  if (!strncmp(key, "the ", 4)) memmove(key, key + 4, strlen(key + 4) + 1);
  if (!*key) {
    free(key);
    return NULL;
  }
  return key;
}

uint32_t mc_utf8_next(const unsigned char **s) {
  const unsigned char *p = *s;
  uint32_t c = *p++;
  int extra = c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC0 ? 1 : 0;
  if (extra) c &= 0x3Fu >> extra;
  while (extra-- && (*p & 0xC0) == 0x80) c = (c << 6) | (*p++ & 0x3Fu);
  *s = p;
  return c;
}

static int one(uint32_t c, uint32_t out[3]) {
  out[0] = c;
  return 1;
}

int mc_text_fold(uint32_t c, uint32_t out[3]) {
  if (c < 0x80) {
    if (c >= 'A' && c <= 'Z') return one(c + 32, out);
    if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9')) return one(c, out);
    if (c == '&') {
      out[0] = 'a', out[1] = 'n', out[2] = 'd';
      return 3;
    }
    if (c == '\'' || c == '.') return MC_FOLD_DROP;
    return c <= ' ' || c == 0x7F ? MC_FOLD_SPACE : MC_FOLD_PUNCT;
  }
  if (c < 0xC0) return c == 0xA0 ? MC_FOLD_SPACE : MC_FOLD_PUNCT; /* Latin-1 symbols */
  if (c <= 0xFF) return k_latin1[c - 0xC0] ? one((unsigned char)k_latin1[c - 0xC0], out) : MC_FOLD_PUNCT;
  if (c <= 0x17F) return one((unsigned char)k_latin_ext_a[c - 0x100], out);
  if (c >= 0x300 && c <= 0x36F) return MC_FOLD_DROP; /* combining accents, as in NFD text */
  if (c >= 0x391 && c <= 0x3A9) return one(c + 0x20, out); /* Greek capitals */
  if (c >= 0x400 && c <= 0x40F) return one(c + 0x50, out); /* Cyrillic Ѐ..Џ */
  if (c >= 0x410 && c <= 0x42F) return one(c + 0x20, out); /* Cyrillic А..Я */
  if (c >= 0x2000 && c <= 0x206F) {
    /* General punctuation: spaces, curly quotes, dashes, ellipsis. */
    if (c <= 0x200B || c == 0x2028 || c == 0x2029 || c == 0x202F || c == 0x205F) return MC_FOLD_SPACE;
    return c == 0x2018 || c == 0x2019 ? MC_FOLD_DROP : MC_FOLD_PUNCT;
  }
  if (c == 0x3000) return MC_FOLD_SPACE;                    /* ideographic space */
  if (c >= 0x3001 && c <= 0x303F) return MC_FOLD_PUNCT;     /* CJK punctuation */
  if (c >= 0xFF01 && c <= 0xFF5E) return mc_text_fold(c - 0xFEE0, out); /* fullwidth ASCII */
  return one(c, out);
}

uint32_t mc_case_fold(uint32_t c) {
  if (c >= 'A' && c <= 'Z') return c + 32;
  if (c == 0xB5) return 0x3BC; /* micro sign: Greek mu, as Java's upper-then-lower case makes it */
  if (c < 0xC0) return c;
  if (c <= 0xDE) return c == 0xD7 ? c : c + 32;
  if (c >= 0x100 && c <= 0x17F) {
    /* Pairs, capital first: even capitals up to U+0137 and from U+014A, odd ones between. */
    if (c == 0x130 || c == 0x131) return 'i';
    if (c == 0x17F) return 's';
    if (c == 0x178) return 0xFF;
    if ((c >= 0x139 && c <= 0x148) || (c >= 0x179 && c <= 0x17E)) return c & 1 ? c + 1 : c;
    if (c == 0x138 || c == 0x149) return c;
    return c & 1 ? c : c + 1;
  }
  if (c == 0x386) return 0x3AC;
  if (c >= 0x388 && c <= 0x38A) return c + 37;
  if (c == 0x38C) return 0x3CC;
  if (c == 0x38E || c == 0x38F) return c + 63;
  if (c >= 0x391 && c <= 0x3AB && c != 0x3A2) return c + 32;
  if (c == 0x3C2) return 0x3C3; /* final sigma, as Java's upper-then-lower case makes it */
  if (c >= 0x400 && c <= 0x40F) return c + 80;
  if (c >= 0x410 && c <= 0x42F) return c + 32;
  if (c >= 0xFF21 && c <= 0xFF3A) return c + 32;
  return c;
}

int mc_utf8_casecmp(const char *a, const char *b) {
  if (!a || !b) return a ? 1 : b ? -1 : 0;
  const unsigned char *p = (const unsigned char *)a, *q = (const unsigned char *)b;
  while (*p && *q) {
    uint32_t x = mc_case_fold(mc_utf8_next(&p)), y = mc_case_fold(mc_utf8_next(&q));
    if (x != y) return x < y ? -1 : 1;
  }
  return *p ? 1 : *q ? -1 : 0;
}
