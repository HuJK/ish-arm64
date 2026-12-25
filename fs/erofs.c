#include "fs/erofs.h"
#include <errno.h>
#include <fcntl.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include "kernel/errno.h"

#define EROFS_MAGIC 0xe0f5e1e2
#define EROFS_SUPER 1024
#define EROFS_SLOT 32

enum { LAYOUT_PLAIN = 0, LAYOUT_INLINE = 2 };

static uint16_t le16(const uint8_t *p) { return (uint16_t) (p[0] | p[1] << 8); }
static uint32_t le32(const uint8_t *p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t) p[3] << 24; }
static uint64_t le64(const uint8_t *p) { return le32(p) | (uint64_t) le32(p + 4) << 32; }

int erofs_open(struct erofs *fs, const char *path) {
    *fs = (struct erofs) {.fd = open(path, O_RDONLY | O_CLOEXEC)};
    if (fs->fd < 0)
        return errno_map();
    struct stat st;
    int err = _EINVAL;
    if (fstat(fs->fd, &st) < 0) {
        err = errno_map();
        goto fail;
    }
    if (st.st_size < EROFS_SUPER + 128)
        goto fail;
    fs->size = st.st_size;
    void *map = mmap(NULL, fs->size, PROT_READ, MAP_PRIVATE, fs->fd, 0);
    if (map == MAP_FAILED) {
        err = errno_map();
        goto fail;
    }
    fs->map = map;
    const uint8_t *super = fs->map + EROFS_SUPER;
    fs->block_bits = super[12];
    fs->meta = (uint64_t) le32(super + 40) << fs->block_bits;
    fs->root = le16(super + 14);
    // Bit 0 of the incompatible features only allows padding in front of compressed data: nothing to know here.
    struct erofs_node root;
    if (le32(super) == EROFS_MAGIC && fs->block_bits >= 9 && fs->block_bits <= 16 && (le32(super + 80) & ~1u) == 0 &&
            erofs_stat(fs, fs->root, &root) == 0 && S_ISDIR(root.mode))
        return 0;
    munmap(map, fs->size);
fail:
    close(fs->fd);
    fs->fd = -1;
    return err;
}

void erofs_close(struct erofs *fs) {
    munmap((void *) fs->map, fs->size);
    close(fs->fd);
}

static bool inside(const struct erofs *fs, uint64_t offset, uint64_t size) { return offset <= fs->size && size <= fs->size - offset; }

int erofs_stat(const struct erofs *fs, uint64_t nid, struct erofs_node *node) {
    uint64_t at = fs->meta + nid * EROFS_SLOT;
    if (nid >= fs->size / EROFS_SLOT || !inside(fs, at, 64))
        return _EIO;
    const uint8_t *p = fs->map + at;
    unsigned format = le16(p), layout = format >> 1 & 7, attributes = le16(p + 2);
    bool extended = format & 1;
    *node = (struct erofs_node) {.mode = le16(p + 4)};
    uint32_t where = le32(p + 16);
    if (extended) {
        node->size = le64(p + 8);
        node->uid = le32(p + 24);
        node->gid = le32(p + 28);
        node->mtime = (int64_t) le64(p + 32);
        node->mtime_nsec = le32(p + 40);
        node->nlink = le32(p + 44);
    } else {
        node->nlink = le16(p + 6);
        node->size = le32(p + 8);
        node->uid = le16(p + 24);
        node->gid = le16(p + 26);
        node->mtime = (int64_t) le64(fs->map + EROFS_SUPER + 24);
        node->mtime_nsec = le32(fs->map + EROFS_SUPER + 32);
    }
    if (S_ISCHR(node->mode) || S_ISBLK(node->mode)) {
        node->rdev = where;
        node->size = 0;
        return 0;
    }
    if (!S_ISREG(node->mode) && !S_ISDIR(node->mode) && !S_ISLNK(node->mode))
        return 0;
    node->data = (uint64_t) where << fs->block_bits;
    uint64_t whole = node->size;
    if (layout == LAYOUT_INLINE) {
        node->tail_size = node->size & ((1u << fs->block_bits) - 1);
        node->tail = at + (extended ? 64 : 32) + (attributes ? 12 + (attributes - 1) * 4 : 0);
        whole -= node->tail_size;
        if (!inside(fs, node->tail, node->tail_size))
            return _EIO;
    } else if (layout != LAYOUT_PLAIN) {
        return _EIO;
    }
    return whole == 0 || inside(fs, node->data, whole) ? 0 : _EIO;
}

size_t erofs_read(const struct erofs *fs, const struct erofs_node *node, void *buf, size_t size, uint64_t offset) {
    if (offset >= node->size)
        return 0;
    if (size > node->size - offset)
        size = node->size - offset;
    uint64_t whole = node->size - node->tail_size;
    size_t first = offset < whole ? (size < whole - offset ? size : whole - offset) : 0;
    if (first > 0)
        memcpy(buf, fs->map + node->data + offset, first);
    if (size > first)
        memcpy((char *) buf + first, fs->map + node->tail + (offset + first - whole), size - first);
    return size;
}

// A block of a folder: `count` entries of 12 bytes, then their names.
struct block {
    const uint8_t *at;
    unsigned size, count;
};

static bool folder_block(const struct erofs *fs, const struct erofs_node *node, uint64_t number, struct block *block) {
    uint64_t offset = number << fs->block_bits;
    if (offset >= node->size)
        return false;
    uint64_t left = node->size - offset;
    block->size = left < (1u << fs->block_bits) ? (unsigned) left : 1u << fs->block_bits;
    block->at = fs->map + (offset < node->size - node->tail_size ? node->data + offset : node->tail);
    if (block->size < 12)
        return false;
    unsigned names = le16(block->at + 8);
    block->count = names / 12;
    return names >= 12 && names <= block->size;
}

static bool block_entry(const struct block *block, unsigned i, struct erofs_entry *entry) {
    const uint8_t *p = block->at + i * 12;
    unsigned start = le16(p + 8), end = i + 1 < block->count ? le16(p + 12 + 8) : block->size;
    if (start > end || end > block->size)
        return false;
    entry->nid = le64(p);
    entry->name = (const char *) block->at + start;
    // The last one may be followed by zeroes.
    entry->length = (unsigned) strnlen(entry->name, end - start);
    return true;
}

static int compare(const struct erofs_entry *entry, const char *name, size_t length) {
    int order = memcmp(entry->name, name, entry->length < length ? entry->length : length);
    return order != 0 ? order : entry->length < length ? -1 : entry->length > length;
}

uint64_t erofs_lookup(const struct erofs *fs, uint64_t folder, const char *name, size_t length) {
    struct erofs_node node;
    if (erofs_stat(fs, folder, &node) < 0 || !S_ISDIR(node.mode))
        return 0;
    // The last block whose first name is not behind this one.
    uint64_t low = 0, high = (node.size + (1u << fs->block_bits) - 1) >> fs->block_bits;
    struct block block;
    struct erofs_entry entry;
    while (high - low > 1) {
        uint64_t middle = low + (high - low) / 2;
        if (!folder_block(fs, &node, middle, &block) || !block_entry(&block, 0, &entry))
            return 0;
        if (compare(&entry, name, length) <= 0)
            low = middle;
        else
            high = middle;
    }
    if (!folder_block(fs, &node, low, &block))
        return 0;
    unsigned from = 0, to = block.count;
    while (from < to) {
        unsigned middle = from + (to - from) / 2;
        if (!block_entry(&block, middle, &entry))
            return 0;
        int order = compare(&entry, name, length);
        if (order == 0)
            return entry.nid;
        if (order < 0)
            from = middle + 1;
        else
            to = middle;
    }
    return 0;
}

void erofs_list(const struct erofs *fs, uint64_t folder, bool (*each)(void *context, const struct erofs_entry *entry), void *context) {
    struct erofs_node node;
    if (erofs_stat(fs, folder, &node) < 0 || !S_ISDIR(node.mode))
        return;
    struct block block;
    for (uint64_t number = 0; folder_block(fs, &node, number, &block); number++) {
        for (unsigned i = 0; i < block.count; i++) {
            struct erofs_entry entry;
            if (!block_entry(&block, i, &entry))
                return;
            if ((entry.length == 1 && entry.name[0] == '.') || (entry.length == 2 && memcmp(entry.name, "..", 2) == 0))
                continue;
            if (!each(context, &entry))
                return;
        }
    }
}
