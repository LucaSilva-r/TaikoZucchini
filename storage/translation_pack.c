#include "translation_pack.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/timer.h>
#include <cell/fs/cell_fs_file_api.h>
#include "core/debug.h"

/* WDT1 map: "WDT1", be32 original size, sha256 original, be32 count, then
 * count x { be32 offset, be32 length, sha256 blob } sorted by offset. Blobs
 * live at <override root>/.translations/<hex sha256>.
 *
 * Patches are spliced into the game's own reads (Green reads assets only via
 * cellFsRead + cellFsLseek; its single cellFsAioRead user is a file copy), so
 * no copy of the archive is ever made.
 * ponytail: the original is matched by size only, not hashed. Green dumps of
 * one size share content; a same-size different file would get wrong bytes. */
typedef struct {
    uint32_t offset, length;
    unsigned char hash[32];
} tp_entry;

typedef struct {
    int fd_plus1; /* 0 = free slot */
    uint32_t count;
    tp_entry *entries;
} tp_file;

#define TP_MAX_OPEN 32

static tp_file g_files[TP_MAX_OPEN];
static volatile int g_lock;
static char g_root[512];

static void lock(void)   { while (__sync_lock_test_and_set(&g_lock, 1)) sys_timer_usleep(100); }
static void unlock(void) { __sync_lock_release(&g_lock); }

static uint32_t read_be32(const unsigned char *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}

static int read_exact(int fd, void *p, size_t len) {
    unsigned char *c = p;
    while (len) {
        uint64_t got = 0;
        if (cellFsRead(fd, c, len, &got) || !got || got > len) return 0;
        c += got;
        len -= (size_t)got;
    }
    return 1;
}

/* fd_plus1 == 0 finds a free slot. Caller holds the lock. */
static tp_file *find(int fd_plus1) {
    for (int i = 0; i < TP_MAX_OPEN; i++)
        if (g_files[i].fd_plus1 == fd_plus1) return &g_files[i];
    return NULL;
}

int translation_pack_attach(int fd, const char *map, const char *override_root) {
    unsigned char header[44], raw[40];
    CellFsStat st;
    tp_entry *entries = NULL;
    int manifest = -1, ok = 0;

    if (fd < 0) return 0;
    if (cellFsOpen(map, CELL_FS_O_RDONLY, &manifest, NULL, 0) ||
        !read_exact(manifest, header, sizeof header) || memcmp(header, "WDT1", 4)) goto done;
    uint32_t size = read_be32(header + 4), count = read_be32(header + 40);
    if (!count || count > size || cellFsFstat(fd, &st) || st.st_size != size) goto done;
    entries = malloc(sizeof(tp_entry) * count);
    if (!entries) goto done;
    uint32_t previous_end = 0;
    for (uint32_t i = 0; i < count; i++) {
        if (!read_exact(manifest, raw, sizeof raw)) goto done;
        entries[i].offset = read_be32(raw);
        entries[i].length = read_be32(raw + 4);
        memcpy(entries[i].hash, raw + 8, 32);
        if (!entries[i].length || entries[i].offset < previous_end ||
            entries[i].offset > size || entries[i].length > size - entries[i].offset) goto done;
        previous_end = entries[i].offset + entries[i].length;
    }
    lock();
    if (!g_root[0]) snprintf(g_root, sizeof g_root, "%s/.translations/", override_root);
    tp_file *slot = find(fd + 1);
    if (!slot) slot = find(0);
    if (slot) {
        free(slot->entries);
        slot->fd_plus1 = fd + 1;
        slot->count = count;
        slot->entries = entries;
        entries = NULL;
        ok = 1;
    }
    unlock();
    if (!ok) dbg_print("[translation] too many open translated files\n");
done:
    free(entries);
    if (manifest >= 0) cellFsClose(manifest);
    return ok;
}

int translation_pack_tracked(int fd) {
    lock();
    int r = fd >= 0 && find(fd + 1) != NULL;
    unlock();
    return r;
}

static void splice(const tp_entry *e, uint64_t pos, unsigned char *buf, uint64_t n) {
    static const char digits[] = "0123456789abcdef";
    char path[600];
    uint64_t from = e->offset > pos ? e->offset : pos;
    uint64_t end = (uint64_t)e->offset + e->length;
    if (end > pos + n) end = pos + n;
    int len = snprintf(path, sizeof path, "%s", g_root);
    if (len < 0 || (size_t)len + 65 > sizeof path) return;
    for (int j = 0; j < 32; j++) {
        path[len++] = digits[e->hash[j] >> 4];
        path[len++] = digits[e->hash[j] & 15];
    }
    path[len] = 0;
    int blob = -1;
    uint64_t at = 0;
    if (cellFsOpen(path, CELL_FS_O_RDONLY, &blob, NULL, 0) ||
        cellFsLseek(blob, (int64_t)(from - e->offset), CELL_FS_SEEK_SET, &at) ||
        !read_exact(blob, buf + (from - pos), (size_t)(end - from)))
        dbg_print("[translation] blob read failed\n");
    if (blob >= 0) cellFsClose(blob);
}

void translation_pack_patch(int fd, uint64_t pos, unsigned char *buf, uint64_t n) {
    tp_entry hits[8];
    if (!n || fd < 0) return;
    lock();
    tp_file *f = find(fd + 1);
    if (!f) { unlock(); return; }
    /* First entry ending after pos; entries are sorted and disjoint. */
    uint32_t lo = 0, hi = f->count;
    while (lo < hi) {
        uint32_t mid = (lo + hi) / 2;
        if ((uint64_t)f->entries[mid].offset + f->entries[mid].length <= pos) lo = mid + 1;
        else hi = mid;
    }
    /* Copy hits out in batches so blob I/O runs without the lock held. */
    for (;;) {
        uint32_t k = 0;
        while (lo < f->count && f->entries[lo].offset < pos + n && k < 8) hits[k++] = f->entries[lo++];
        unlock();
        if (!k) return;
        for (uint32_t i = 0; i < k; i++) splice(&hits[i], pos, buf, n);
        lock();
        f = find(fd + 1);
        if (!f) { unlock(); return; }
    }
}

void translation_pack_detach(int fd) {
    if (fd < 0) return;
    lock();
    tp_file *f = find(fd + 1);
    if (f) {
        free(f->entries);
        f->entries = NULL;
        f->count = 0;
        f->fd_plus1 = 0;
    }
    unlock();
}
