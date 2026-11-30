#include "translation_pack.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <cell/fs/cell_fs_file_api.h>
#include "mbedtls/sha256.h"

/* One build at a time, bounded memory independent of the archive size. */
static unsigned char copy_buffer[64 * 1024];

static uint32_t read_be32(const unsigned char *p) {
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8) | p[3];
}

static int read_exact(int fd, unsigned char *p, size_t len) {
    while (len) {
        uint64_t got = 0;
        if (cellFsRead(fd, p, len, &got) || !got || got > len) return 0;
        p += got;
        len -= (size_t)got;
    }
    return 1;
}

static int copy_hashed(int from, int to, uint32_t len, const unsigned char *expected) {
    mbedtls_sha256_context sha;
    unsigned char digest[32];
    int ok = 0;
    mbedtls_sha256_init(&sha);
    if (mbedtls_sha256_starts(&sha, 0)) goto done;
    while (len) {
        size_t n = len < sizeof(copy_buffer) ? len : sizeof(copy_buffer);
        if (!read_exact(from, copy_buffer, n) || mbedtls_sha256_update(&sha, copy_buffer, n)) goto done;
        size_t pos = 0;
        while (pos < n) {
            uint64_t wrote = 0;
            if (cellFsWrite(to, copy_buffer + pos, n - pos, &wrote) || !wrote || wrote > n - pos) goto done;
            pos += (size_t)wrote;
        }
        len -= (uint32_t)n;
    }
    ok = !mbedtls_sha256_finish(&sha, digest) && !memcmp(expected, digest, sizeof(digest));
done:
    mbedtls_sha256_free(&sha);
    return ok;
}

static int check_length(int fd, uint64_t expected) {
    CellFsStat st;
    return !cellFsFstat(fd, &st) && st.st_size == expected;
}

int translation_pack_build(const char *source, const char *map, const char *override_root,
                           const char *cache) {
    unsigned char header[44], entry[40];
    char temporary[512], path[512], hex[65];
    const char digits[] = "0123456789abcdef";
    int original = -1, manifest = -1, output = -1, blob = -1, ok = 0, created = 0;
    int n = snprintf(temporary, sizeof(temporary), "%s.partial", cache);
    if (n < 0 || (size_t)n >= sizeof(temporary)) return 0;
    if (cellFsOpen(map, CELL_FS_O_RDONLY, &manifest, NULL, 0) ||
        !read_exact(manifest, header, sizeof(header)) || memcmp(header, "WDT1", 4)) goto done;
    uint32_t size = read_be32(header + 4), count = read_be32(header + 40);
    if (!count || count > size || !check_length(manifest, 44ULL + 40ULL * count)) goto done;
    if (cellFsOpen(source, CELL_FS_O_RDONLY, &original, NULL, 0) || !check_length(original, size)) goto done;
    if (cellFsOpen(temporary, CELL_FS_O_CREAT | CELL_FS_O_TRUNC | CELL_FS_O_WRONLY, &output, NULL, 0)) goto done;
    created = 1;
    if (!copy_hashed(original, output, size, header + 8)) goto done;
    uint32_t previous_end = 0;
    for (uint32_t i = 0; i < count; i++) {
        if (!read_exact(manifest, entry, sizeof(entry))) goto done;
        uint32_t offset = read_be32(entry), length = read_be32(entry + 4);
        if (!length || offset < previous_end || offset > size || length > size - offset) goto done;
        previous_end = offset + length;
        for (int j = 0; j < 32; j++) {
            hex[2*j] = digits[entry[8+j] >> 4];
            hex[2*j+1] = digits[entry[8+j] & 15];
        }
        hex[64] = 0;
        n = snprintf(path, sizeof(path), "%s/.translations/%s", override_root, hex);
        uint64_t position = 0;
        if (n < 0 || (size_t)n >= sizeof(path) ||
            cellFsOpen(path, CELL_FS_O_RDONLY, &blob, NULL, 0) || !check_length(blob, length) ||
            cellFsLseek(output, offset, CELL_FS_SEEK_SET, &position) || position != offset ||
            !copy_hashed(blob, output, length, entry + 8)) goto done;
        cellFsClose(blob);
        blob = -1;
    }
    if (cellFsFsync(output)) goto done;
    int close_result = cellFsClose(output);
    output = -1;
    if (close_result) goto done;
    /* The previous session's cache is never served without rebuilding it this session. */
    cellFsUnlink(cache);
    ok = cellFsRename(temporary, cache) == CELL_FS_SUCCEEDED;
done:
    if (blob >= 0) cellFsClose(blob);
    if (output >= 0) cellFsClose(output);
    if (original >= 0) cellFsClose(original);
    if (manifest >= 0) cellFsClose(manifest);
    if (!ok && created) cellFsUnlink(temporary);
    return ok;
}
