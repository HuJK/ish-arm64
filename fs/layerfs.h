#ifndef FS_LAYERFS_H
#define FS_LAYERFS_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
struct mount;
struct fs_ops;

// The file system of a container's root: what it writes lies over read-only images (fs/erofs.h).
//
// What it writes is in a folder of the host's, the store:
//
//   fs.db    names, attributes, links, the content of small files, and which files of the images are gone
//   data/N   the content of file N, once it is larger than LAYERFS_SMALL
//
// So the host's file system is never asked for a guest's name, a link, an owner or a mode, never has an open file renamed,
// and gets the room of a removed file back. A name may be any bytes.
//
// - A file of an image is copied as a whole before it is written to; a change of only its mode or owner copies nothing.
//   The copy keeps the inode number, so its other names have the new content too.
// - Small files are in memory while they are open: written back when the last one closes them, on fsync, and every few
//   seconds.
// - Without a store everything is in memory (a mount of files the kernel itself makes: layerfs_put).
//
// Mounting: `source` is the store's folder ("": none), `info` the images' paths from the top one down, one in a line.

#define LAYERFS_SMALL (64 << 10)
#define LAYERFS_IMAGES 4

extern const struct fs_ops layerfs;

// Writes back what is only in memory.
void layerfs_sync(struct mount *mount);
// Makes a file (and the folders above it) also where the guest may not write; NULL as `data` takes the path away.
int layerfs_put(struct mount *mount, const char *path, const void *data, size_t size, unsigned mode);
// The files a store has of its own, in no order: calls `each` with their paths until it says false. The store must not be
// mounted. 0, or a negative errno.
int layerfs_list(const char *store, bool (*each)(void *context, const char *path), void *context);

#endif
