/* Helpers for the import tests. */
#ifndef KITHSONG_IMPORT_TEST_H
#define KITHSONG_IMPORT_TEST_H

#include "kithcore/kithcore.h"

/* How many of an item's matches are releases, not counting "Existing tags". */
static inline int releases(const mc_import_item *it) {
  int n = 0;
  for (int i = 0; i < it->match_count; i++) n += !it->matches[i].existing_tags;
  return n;
}

#endif
