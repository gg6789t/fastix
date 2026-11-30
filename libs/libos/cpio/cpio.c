/* cpio.c - bounds-checked SVR4 newc ("070701") CPIO reader (see libos/cpio.h). */
#include <stdbool.h>

#include <fastix/config.h>
#include <fastix/errno.h>
#include <libos/cpio.h>
#include <libos/mem.h>

#define CPIO_HDR_LEN 110u

static int parse_hex8(const uint8_t *p, uint32_t *out)
{
    uint32_t v = 0;
    for (unsigned i = 0; i < 8; i++) {
        uint8_t c = p[i];
        uint32_t d;
        if (c >= '0' && c <= '9') {
            d = (uint32_t)(c - '0');
        } else if (c >= 'a' && c <= 'f') {
            d = (uint32_t)(c - 'a' + 10);
        } else if (c >= 'A' && c <= 'F') {
            d = (uint32_t)(c - 'A' + 10);
        } else {
            return -FASTIX_EINVAL;
        }
        v = (v << 4) | d;
    }
    *out = v;
    return 0;
}

static size_t align4(size_t n)
{
    return (n + 3u) & ~(size_t)3u;
}

/* Strips leading '/' and "./" segments from an archive path. */
static const char *strip_prefix(const char *s, size_t *len)
{
    size_t n = *len;
    for (;;) {
        if (n > 0 && s[0] == '/') {
            s++;
            n--;
        } else if (n >= 2 && s[0] == '.' && s[1] == '/') {
            s += 2;
            n -= 2;
        } else {
            break;
        }
    }
    *len = n;
    return s;
}

/* Rejects any path containing a ".." component. */
static bool has_dotdot(const char *s, size_t len)
{
    size_t i = 0;
    while (i < len) {
        size_t start = i;
        while (i < len && s[i] != '/') {
            i++;
        }
        if (i - start == 2 && s[start] == '.' && s[start + 1] == '.') {
            return true;
        }
        while (i < len && s[i] == '/') {
            i++;
        }
    }
    return false;
}

int cpio_next(const void *archive, size_t len, size_t *cursor, struct cpio_entry *out)
{
    if (archive == NULL || cursor == NULL || out == NULL) {
        return -FASTIX_EINVAL;
    }
    size_t off = *cursor;
    if (off > len || len - off < CPIO_HDR_LEN) {
        return -FASTIX_EINVAL;
    }
    const uint8_t *base = archive;
    const uint8_t *hdr = base + off;
    if (memcmp(hdr, "070701", 6) != 0 && memcmp(hdr, "070702", 6) != 0) {
        return -FASTIX_EINVAL;
    }

    uint32_t fields[13];
    for (unsigned i = 0; i < 13; i++) {
        if (parse_hex8(hdr + 6u + i * 8u, &fields[i]) != 0) {
            return -FASTIX_EINVAL;
        }
    }
    uint32_t namesize = fields[11];
    uint32_t filesize = fields[6];
    if (namesize == 0 || namesize > FASTIX_PATH_MAX) {
        return -FASTIX_EINVAL;
    }

    size_t name_off = off + CPIO_HDR_LEN;
    if (namesize > len - name_off) {
        return -FASTIX_EINVAL;
    }
    const char *raw_name = (const char *)(base + name_off);
    if (raw_name[namesize - 1u] != '\0') {
        return -FASTIX_EINVAL;
    }
    for (uint32_t i = 0; i + 1u < namesize; i++) {
        if (raw_name[i] == '\0') {
            return -FASTIX_EINVAL; /* embedded NUL */
        }
    }

    size_t hdr_and_name = align4(CPIO_HDR_LEN + (size_t)namesize);
    if (hdr_and_name > len - off) {
        return -FASTIX_EINVAL;
    }
    size_t data_off = off + hdr_and_name;
    size_t data_padded = align4((size_t)filesize);
    if (data_padded < (size_t)filesize || data_padded > len - data_off) {
        return -FASTIX_EINVAL;
    }

    *cursor = data_off + data_padded;
    if (namesize == 11u && memcmp(raw_name, "TRAILER!!!", 11) == 0) {
        return 0;
    }

    size_t nlen = (size_t)(namesize - 1u);
    const char *name = strip_prefix(raw_name, &nlen);
    if (has_dotdot(name, nlen)) {
        return -FASTIX_EINVAL;
    }

    *out = (struct cpio_entry){
        .name = name,
        .name_len = nlen,
        .data = base + data_off,
        .size = filesize,
        .ino = fields[0],
        .mode = fields[1],
        .uid = fields[2],
        .gid = fields[3],
        .nlink = fields[4],
        .mtime = fields[5],
        .devmajor = fields[7],
        .devminor = fields[8],
    };
    return 1;
}

int cpio_find(const void *archive, size_t len, const char *path, struct cpio_entry *out)
{
    if (path == NULL) {
        return -FASTIX_EINVAL;
    }
    size_t plen = 0;
    while (path[plen] != '\0') {
        plen++;
    }
    const char *want = strip_prefix(path, &plen);
    if (plen == 0) {
        return -FASTIX_ENOENT;
    }

    size_t cursor = 0;
    struct cpio_entry e;
    for (;;) {
        int r = cpio_next(archive, len, &cursor, &e);
        if (r < 0) {
            return r;
        }
        if (r == 0) {
            return -FASTIX_ENOENT;
        }
        if (e.name_len == plen && memcmp(e.name, want, plen) == 0) {
            *out = e;
            return 0;
        }
    }
}
