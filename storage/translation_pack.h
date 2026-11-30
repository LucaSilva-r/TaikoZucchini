#ifndef TAIKO_TRANSLATION_PACK_H
#define TAIKO_TRANSLATION_PACK_H

/* Build a same-length cache file from a WDT1 map and its verified texture blobs.
 * The caller serializes builds and supplies private cache paths. */
int translation_pack_build(const char *source, const char *map, const char *override_root,
                           const char *cache);

#endif
