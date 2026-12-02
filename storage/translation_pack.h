#ifndef TAIKO_TRANSLATION_PACK_H
#define TAIKO_TRANSLATION_PACK_H

#include <stdint.h>

/* Track fd (already open on the original archive) against a WDT1 map. Fails
 * when the map is malformed or the archive size differs from the one the map
 * was exported from; the fd is then served untouched. */
int translation_pack_attach(int fd, const char *map, const char *override_root);
int translation_pack_tracked(int fd);
/* buf holds n bytes the game just read at file offset pos: splice the blobs in. */
void translation_pack_patch(int fd, uint64_t pos, unsigned char *buf, uint64_t n);
void translation_pack_detach(int fd);

#endif
