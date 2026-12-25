#include "fs/layerfs.h"
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <limits.h>
#include <poll.h>
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include "debug.h"
#include "fs/dev.h"
#include "fs/erofs.h"
#include "fs/fd.h"
#include "fs/path.h"
#include "fs/real.h"
#include "fs/stat.h"
#include "kernel/calls.h"
#include "kernel/errno.h"
#include "kernel/fs.h"
#include "kernel/task.h"
#include "util/sync.h"

// Inode numbers: what the store made counts up from 1 (the root); a file of an image is its image's and its nid.
#define IMAGE_INO(image, nid) ((uint64_t) ((image) + 1) << 48 | (nid))
#define ROOT_INO 1
// How long a small file may stay changed in memory only.
#define WRITE_BACK_NS (5 * 1000000000LL)
// Names nobody uses are remembered up to this many.
#define IDLE_NAMES 8192
#define NAME_BUCKETS 4096
#define NODE_BUCKETS 1024

enum place {
    IN_IMAGE,   // as it came
    IN_DB,      // small: a row of "contents"; in memory while open
    IN_FILE,    // data/<ino>
};

struct node {
    uint64_t ino;
    struct node *next;          // of its bucket
    // By fs->lock:
    unsigned refs;              // names and descriptors that have it
    unsigned opens;             // descriptors
    bool saved;                 // it has a row
    struct node *fresh;         // the next that got its row in this transaction
    uint64_t low[LAYERFS_IMAGES];   // what it is in each image: a folder is all of them, of a file only the first one counts
    // Changed with both locks, read with either:
    uint32_t mode, uid, gid, rdev, nlink;
    enum place place;
    // By `lock` (always taken after fs->lock):
    lock_t lock;
    struct timespec atime, mtime, ctime;
    uint64_t size;
    char *content;              // of a small one, and of a link: NULL until it is needed
    size_t room;
    bool changed;
    int64_t changed_since;
    int host;                   // data/<ino>, or -1
};

// A name in a folder. Those that are not there are remembered, too (without a node).
struct name {
    struct name *parent;
    struct name *next;          // of its bucket
    struct list idle;
    struct node *node;
    unsigned refs;              // names under it, and descriptors
    bool gone;                  // removed or replaced; found by nobody
    unsigned length;
    char *text;
};

enum {
    GET_NODE, PUT_NODE, DROP_NODE, GET_CONTENT, PUT_CONTENT, DROP_CONTENT, GET_NAME, PUT_NAME, DROP_NAME, DROP_NAMES, LIST_NAMES,
    BEGIN, COMMIT, ROLLBACK, STATEMENTS
};

struct layerfs {
    lock_t lock;
    bool in_memory;
    int dir, data;              // the store, and its folder "data"
    dev_t_ dev;
    unsigned images;
    struct erofs image[LAYERFS_IMAGES];
    sqlite3 *db;
    sqlite3_stmt *sql[STATEMENTS];
    uint64_t next_ino;
    struct node *fresh;
    struct name *root;
    struct name *names[NAME_BUCKETS];
    struct node *nodes[NODE_BUCKETS];
    struct list idle;
    unsigned idle_count;
};

struct snapshot {
    size_t count, room;
    struct entry { uint64_t ino; unsigned rank; char *text; } *entries;
};

// fd->fs_data
struct open {
    struct name *name;
    struct node *node;
    struct snapshot *list;
    bool reads, writes;
};

static struct layerfs *of(struct mount *mount) { return mount->data; }

static struct timespec now(void) {
    struct timespec t;
    clock_gettime(CLOCK_REALTIME, &t);
    return t;
}
static int64_t ns(struct timespec t) { return t.tv_sec * 1000000000LL + t.tv_nsec; }
static struct timespec from_ns(int64_t t) {
    int64_t s = t / 1000000000, rest = t % 1000000000;
    if (rest < 0) {
        rest += 1000000000;
        s--;
    }
    return (struct timespec) {.tv_sec = s, .tv_nsec = rest};
}

// ==== The database ====

static const char *const statements[STATEMENTS] = {
    [GET_NODE] = "select mode, uid, gid, rdev, nlink, size, atime, mtime, ctime, place, low from nodes where ino = ?",
    [PUT_NODE] = "insert or replace into nodes (ino, mode, uid, gid, rdev, nlink, size, atime, mtime, ctime, place, low) values (?,?,?,?,?,?,?,?,?,?,?,?)",
    [DROP_NODE] = "delete from nodes where ino = ?",
    [GET_CONTENT] = "select data from contents where ino = ?",
    [PUT_CONTENT] = "insert or replace into contents (ino, data) values (?, ?)",
    [DROP_CONTENT] = "delete from contents where ino = ?",
    [GET_NAME] = "select ino from names where parent = ? and name = ?",
    [PUT_NAME] = "insert or replace into names (parent, name, ino) values (?, ?, ?)",
    [DROP_NAME] = "delete from names where parent = ? and name = ?",
    [DROP_NAMES] = "delete from names where parent = ?",
    [LIST_NAMES] = "select name, ino from names where parent = ?",
    [BEGIN] = "begin immediate",
    [COMMIT] = "commit",
    [ROLLBACK] = "rollback",
};

// SQLite's errors, as a disk's.
static int db_error(struct layerfs *fs) {
    int code = sqlite3_errcode(fs->db);
    printk("layerfs: %s\n", sqlite3_errmsg(fs->db));
    return code == SQLITE_FULL ? _ENOSPC : _EIO;
}

// Runs a statement that gives no rows, with what was bound to it.
static int run(struct layerfs *fs, int which) {
    sqlite3_stmt *s = fs->sql[which];
    int result = sqlite3_step(s), err = result == SQLITE_DONE || result == SQLITE_ROW ? 0 : db_error(fs);
    sqlite3_reset(s);
    sqlite3_clear_bindings(s);
    return err;
}

static int run_ino(struct layerfs *fs, int which, uint64_t ino) {
    sqlite3_bind_int64(fs->sql[which], 1, (int64_t) ino);
    return run(fs, which);
}

static int begin(struct layerfs *fs) { return run(fs, BEGIN); }
// Ends what `begin` began: all of it, or with an error nothing of it.
static int end(struct layerfs *fs, int err) {
    if (err == 0)
        err = run(fs, COMMIT);
    if (err < 0)
        run(fs, ROLLBACK);
    while (fs->fresh != NULL) {
        struct node *node = fs->fresh;
        fs->fresh = node->fresh;
        node->fresh = NULL;
        node->saved = err == 0;
    }
    return err;
}

static int put_name(struct layerfs *fs, uint64_t parent, const char *text, size_t length, uint64_t ino) {
    sqlite3_stmt *s = fs->sql[PUT_NAME];
    sqlite3_bind_int64(s, 1, (int64_t) parent);
    sqlite3_bind_blob(s, 2, text, (int) length, SQLITE_STATIC);
    sqlite3_bind_int64(s, 3, (int64_t) ino);
    return run(fs, PUT_NAME);
}

static int put_node(struct layerfs *fs, struct node *node) {
    sqlite3_stmt *s = fs->sql[PUT_NODE];
    int64_t values[] = {(int64_t) node->ino, node->mode, node->uid, node->gid, node->rdev, node->nlink, (int64_t) node->size,
                        ns(node->atime), ns(node->mtime), ns(node->ctime), node->place};
    for (int i = 0; i < 11; i++)
        sqlite3_bind_int64(s, i + 1, values[i]);
    sqlite3_bind_blob(s, 12, node->low, sizeof(node->low), SQLITE_STATIC);
    int err = run(fs, PUT_NODE);
    if (err == 0 && !node->saved) {
        node->saved = true;
        node->fresh = fs->fresh;
        fs->fresh = node;
    }
    return err;
}

static int put_content(struct layerfs *fs, struct node *node) {
    sqlite3_stmt *s = fs->sql[PUT_CONTENT];
    sqlite3_bind_int64(s, 1, (int64_t) node->ino);
    sqlite3_bind_blob(s, 2, node->content != NULL ? node->content : "", (int) node->size, SQLITE_STATIC);
    return run(fs, PUT_CONTENT);
}

// ==== Nodes ====

static void data_name(char *out, size_t size, uint64_t ino) { snprintf(out, size, "%" PRIu64, ino); }

static struct node *node_new(uint64_t ino) {
    struct node *node = calloc(1, sizeof(struct node));
    if (node == NULL)
        return NULL;
    node->ino = ino;
    node->host = -1;
    lock_init(&node->lock);
    return node;
}

static void node_free(struct node *node) {
    if (node->host >= 0)
        close(node->host);
    free(node->content);
    free(node);
}

static void node_keep(struct layerfs *fs, struct node *node) {
    struct node **bucket = &fs->nodes[node->ino % NODE_BUCKETS];
    node->next = *bucket;
    *bucket = node;
}

// The node with this number: known, saved, or an image's. NULL with *err.
static struct node *node_get(struct layerfs *fs, uint64_t ino, int *err) {
    for (struct node *node = fs->nodes[ino % NODE_BUCKETS]; node != NULL; node = node->next) {
        if (node->ino == ino)
            return node;
    }
    struct node *node = node_new(ino);
    if (node == NULL) {
        *err = _ENOMEM;
        return NULL;
    }
    sqlite3_stmt *s = fs->sql[GET_NODE];
    sqlite3_bind_int64(s, 1, (int64_t) ino);
    int result = sqlite3_step(s);
    if (result == SQLITE_ROW) {
        node->saved = true;
        node->mode = (uint32_t) sqlite3_column_int64(s, 0);
        node->uid = (uint32_t) sqlite3_column_int64(s, 1);
        node->gid = (uint32_t) sqlite3_column_int64(s, 2);
        node->rdev = (uint32_t) sqlite3_column_int64(s, 3);
        node->nlink = (uint32_t) sqlite3_column_int64(s, 4);
        node->size = (uint64_t) sqlite3_column_int64(s, 5);
        node->atime = from_ns(sqlite3_column_int64(s, 6));
        node->mtime = from_ns(sqlite3_column_int64(s, 7));
        node->ctime = from_ns(sqlite3_column_int64(s, 8));
        node->place = (enum place) sqlite3_column_int(s, 9);
        if (sqlite3_column_bytes(s, 10) == sizeof(node->low))
            memcpy(node->low, sqlite3_column_blob(s, 10), sizeof(node->low));
    }
    sqlite3_reset(s);
    if (result != SQLITE_ROW) {
        unsigned image = (unsigned) (ino >> 48);
        uint64_t nid = ino & ((1ULL << 48) - 1);
        struct erofs_node lower;
        *err = result != SQLITE_DONE ? db_error(fs) : image == 0 || image > fs->images ? _EIO : erofs_stat(&fs->image[image - 1], nid, &lower);
        if (*err < 0) {
            node_free(node);
            return NULL;
        }
        node->mode = lower.mode;
        node->uid = lower.uid;
        node->gid = lower.gid;
        node->rdev = lower.rdev;
        node->nlink = S_ISDIR(lower.mode) ? 1 : lower.nlink;
        node->size = S_ISDIR(lower.mode) ? 0 : lower.size;
        node->atime = node->mtime = node->ctime = (struct timespec) {.tv_sec = lower.mtime, .tv_nsec = lower.mtime_nsec};
        node->low[image - 1] = nid;
    }
    node_keep(fs, node);
    return node;
}

// What an image has of a file, with the image it is in.
static const struct erofs *lower(struct layerfs *fs, const struct node *node, struct erofs_node *out) {
    for (unsigned i = 0; i < fs->images; i++) {
        if (node->low[i] != 0)
            return erofs_stat(&fs->image[i], node->low[i], out) == 0 ? &fs->image[i] : NULL;
    }
    return NULL;
}

// Its rows and its file go. In a transaction.
static int erase(struct layerfs *fs, struct node *node) {
    int err = run_ino(fs, DROP_NODE, node->ino);
    if (err == 0 && (S_ISREG(node->mode) || S_ISLNK(node->mode)))
        err = run_ino(fs, DROP_CONTENT, node->ino);
    if (err == 0 && S_ISDIR(node->mode))
        err = run_ino(fs, DROP_NAMES, node->ino);
    return err;
}

static void erase_file(struct layerfs *fs, struct node *node) {
    if (node->place != IN_FILE || fs->data < 0)
        return;
    char text[32];
    data_name(text, sizeof(text), node->ino);
    unlinkat(fs->data, text, 0);
}

static void node_ref(struct node *node) { node->refs++; }

static void node_unref(struct layerfs *fs, struct node *node) {
    if (node == NULL || --node->refs > 0)
        return;
    struct node **link = &fs->nodes[node->ino % NODE_BUCKETS];
    while (*link != node)
        link = &(*link)->next;
    *link = node->next;
    node_free(node);
}

// Gives an image's file or folder its row, and with it its name: a store says by itself what is in it. In a transaction.
static int save(struct layerfs *fs, struct name *name) {
    struct node *node = name->node;
    if (node == NULL || node->saved)
        return 0;
    int err = put_node(fs, node);
    if (err < 0 || name->parent == NULL || name->gone)
        return err;
    err = save(fs, name->parent);
    return err < 0 ? err : put_name(fs, name->parent->node->ino, name->text, name->length, node->ino);
}

// The same, in one of its own: before anything about the file changes.
static int keep(struct layerfs *fs, struct name *name) {
    if (name->node == NULL || name->node->saved)
        return 0;
    int err = begin(fs);
    return err < 0 ? err : end(fs, save(fs, name));
}

// A node's row, by itself.
static int put(struct layerfs *fs, struct node *node) {
    int err = begin(fs);
    return err < 0 ? err : end(fs, put_node(fs, node));
}

// ==== What a file has in it ====

// Needs both locks.
static int load(struct layerfs *fs, struct node *node) {
    if (node->content != NULL || node->place != IN_DB)
        return 0;
    sqlite3_stmt *s = fs->sql[GET_CONTENT];
    sqlite3_bind_int64(s, 1, (int64_t) node->ino);
    int result = sqlite3_step(s), err = 0;
    size_t size = result == SQLITE_ROW ? (size_t) sqlite3_column_bytes(s, 0) : 0;
    if (result != SQLITE_ROW && result != SQLITE_DONE) {
        err = db_error(fs);
    } else if ((node->content = malloc(size + 1)) == NULL) {
        err = _ENOMEM;
    } else {
        if (size > 0)
            memcpy(node->content, sqlite3_column_blob(s, 0), size);
        node->room = size + 1;
        node->size = size;
    }
    sqlite3_reset(s);
    return err;
}

static int write_all(int fd, const void *data, size_t size) {
    for (size_t done = 0; done < size; ) {
        ssize_t n = write(fd, (const char *) data + done, size - done);
        if (n < 0 && errno == EINTR)
            continue;
        if (n <= 0)
            return n < 0 ? errno_map() : _EIO;
        done += (size_t) n;
    }
    return 0;
}

// Opens data/<ino> into node->host.
static int open_file(struct layerfs *fs, struct node *node, int flags) {
    if (node->host >= 0)
        return 0;
    char text[32];
    data_name(text, sizeof(text), node->ino);
    node->host = openat(fs->data, text, O_RDWR | O_CLOEXEC | flags, 0600);
    return node->host < 0 ? errno_map() : 0;
}

// Saves a file whose content has moved: `before` is where it was. Undoes the move with an error. Both locks.
static int moved(struct layerfs *fs, struct node *node, enum place before) {
    int err = begin(fs);
    if (err == 0) {
        err = node->place == IN_DB ? put_content(fs, node) : run_ino(fs, DROP_CONTENT, node->ino);
        if (err == 0)
            err = put_node(fs, node);
        err = end(fs, err);
    }
    if (err == 0) {
        node->changed = false;
        return 0;
    }
    if (node->place == IN_FILE) {
        erase_file(fs, node);
        close(node->host);
        node->host = -1;
    }
    node->place = before;
    return err;
}

// Gives it a file of the host's. Both locks.
static int to_file(struct layerfs *fs, struct node *node) {
    if (node->place == IN_FILE)
        return 0;
    if (fs->in_memory)
        return _EFBIG;
    int err = load(fs, node);
    if (err < 0 || (err = open_file(fs, node, O_CREAT | O_TRUNC)) < 0)
        return err;
    struct timespec times[2] = {node->atime, node->mtime};
    enum place before = node->place;
    if (before == IN_DB) {
        err = write_all(node->host, node->content, node->size);
    } else {
        struct erofs_node low;
        const struct erofs *image = lower(fs, node, &low);
        char *part = malloc(1 << 18);
        if (image == NULL || part == NULL)
            err = part == NULL ? _ENOMEM : _EIO;
        for (uint64_t at = 0; err == 0 && at < node->size; at += 1 << 18)
            err = write_all(node->host, part, erofs_read(image, &low, part, 1 << 18, at));
        free(part);
    }
    futimens(node->host, times);
    node->place = IN_FILE;
    if (err < 0) {
        erase_file(fs, node);
        close(node->host);
        node->host = -1;
        node->place = before;
        return err;
    }
    err = moved(fs, node, before);
    if (err == 0) {
        free(node->content);
        node->content = NULL;
    }
    return err;
}

// It is about to be written to: what an image has is copied, `keep` bytes of it. Both locks.
static int own(struct layerfs *fs, struct node *node, uint64_t keep) {
    if (!S_ISREG(node->mode) || node->place != IN_IMAGE)
        return 0;
    uint64_t size = node->size < keep ? node->size : keep;
    if (size > LAYERFS_SMALL && !fs->in_memory)
        return to_file(fs, node);
    struct erofs_node low;
    const struct erofs *image = lower(fs, node, &low);
    char *content = malloc(size + 1);
    if (content == NULL)
        return _ENOMEM;
    if (size > 0 && (image == NULL || erofs_read(image, &low, content, size, 0) != size)) {
        free(content);
        return _EIO;
    }
    uint64_t whole = node->size;
    node->content = content;
    node->room = size + 1;
    node->size = size;
    node->place = IN_DB;
    int err = moved(fs, node, IN_IMAGE);
    if (err < 0) {
        node->size = whole;
        node->content = NULL;
        free(content);
    }
    return err;
}

// Writes a small one back. Both locks.
static int write_back(struct layerfs *fs, struct node *node) {
    if (!node->changed || node->place != IN_DB)
        return 0;
    if (node->nlink == 0) // nobody will read it again
        return 0;
    return moved(fs, node, IN_DB);
}

static int resize(struct layerfs *fs, struct node *node, uint64_t size) {
    int err = own(fs, node, size);
    if (err == 0)
        err = load(fs, node);
    if (err == 0 && node->place == IN_DB && size > LAYERFS_SMALL && !fs->in_memory)
        err = to_file(fs, node);
    if (err < 0)
        return err;
    if (node->place == IN_FILE) {
        if ((err = open_file(fs, node, 0)) < 0)
            return err;
        return ftruncate(node->host, (off_t) size) < 0 ? errno_map() : 0;
    }
    if (size + 1 > node->room) {
        char *more = realloc(node->content, size + 1);
        if (more == NULL)
            return _ENOMEM;
        node->content = more;
        node->room = size + 1;
    }
    if (size > node->size)
        memset(node->content + node->size, 0, size - node->size);
    node->size = size;
    node->mtime = node->ctime = now();
    if (!node->changed)
        node->changed_since = ns(node->mtime);
    node->changed = true;
    return node->opens > 0 ? 0 : write_back(fs, node);
}

// ==== Names ====

static unsigned bucket(const struct name *parent, const char *text, size_t length) {
    uint64_t hash = (uintptr_t) parent >> 4;
    for (size_t i = 0; i < length; i++)
        hash = (hash ^ (unsigned char) text[i]) * 1099511628211ULL;
    return (unsigned) (hash ^ hash >> 32) % NAME_BUCKETS;
}

static void name_ref(struct layerfs *fs, struct name *name) {
    if (name->refs++ == 0 && !list_null(&name->idle)) {
        list_remove(&name->idle);
        fs->idle_count--;
    }
}

static void name_hide(struct layerfs *fs, struct name *name) {
    struct name **link = &fs->names[bucket(name->parent, name->text, name->length)];
    while (*link != NULL && *link != name)
        link = &(*link)->next;
    if (*link != NULL)
        *link = name->next;
    name->next = NULL;
}

static void name_show(struct layerfs *fs, struct name *name) {
    struct name **link = &fs->names[bucket(name->parent, name->text, name->length)];
    name->next = *link;
    *link = name;
}

static void name_unref(struct layerfs *fs, struct name *name);

static void name_free(struct layerfs *fs, struct name *name) {
    if (!list_null(&name->idle)) {
        list_remove(&name->idle);
        fs->idle_count--;
    }
    if (!name->gone)
        name_hide(fs, name);
    node_unref(fs, name->node);
    struct name *parent = name->parent;
    free(name->text);
    free(name);
    if (parent != NULL)
        name_unref(fs, parent);
}

static void name_unref(struct layerfs *fs, struct name *name) {
    if (--name->refs > 0)
        return;
    if (name->gone)
        return name_free(fs, name);
    list_add_tail(&fs->idle, &name->idle);
    fs->idle_count++;
}

// Whoever has it open keeps it; nobody finds it any more.
static void name_forget(struct layerfs *fs, struct name *name) {
    name_hide(fs, name);
    name->gone = true;
    node_unref(fs, name->node);
    name->node = NULL;
    if (name->refs == 0)
        name_free(fs, name);
}

static struct name *name_new(struct layerfs *fs, struct name *parent, const char *text, size_t length, struct node *node) {
    struct name *name = calloc(1, sizeof(struct name));
    if (name == NULL || (name->text = malloc(length + 1)) == NULL) {
        free(name);
        return NULL;
    }
    memcpy(name->text, text, length);
    name->text[length] = '\0';
    name->length = (unsigned) length;
    if (parent != NULL) {
        name->parent = parent;
        name_ref(fs, parent);
    }
    if ((name->node = node) != NULL)
        node_ref(node);
    name_show(fs, name);
    list_add_tail(&fs->idle, &name->idle);
    fs->idle_count++;
    return name;
}

static void enter(struct layerfs *fs) { lock(&fs->lock); }
// Names nobody uses go here, and nowhere else: what was looked up is there until then.
static void leave(struct layerfs *fs) {
    while (fs->idle_count > IDLE_NAMES)
        name_free(fs, list_first_entry(&fs->idle, struct name, idle));
    unlock(&fs->lock);
}

// What the images have under this name in a folder: the first one's nid (0: nothing), and all of a folder's into `low`.
static uint64_t find_lower(struct layerfs *fs, const struct node *folder, const char *text, size_t length, uint64_t low[LAYERFS_IMAGES], unsigned *image) {
    uint64_t first = 0;
    for (unsigned i = 0; i < fs->images; i++) {
        uint64_t nid = folder->low[i] != 0 ? erofs_lookup(&fs->image[i], folder->low[i], text, length) : 0;
        struct erofs_node node;
        if (nid == 0 || erofs_stat(&fs->image[i], nid, &node) < 0)
            continue;
        bool is_folder = S_ISDIR(node.mode);
        if (first == 0) {
            first = nid;
            *image = i;
        } else if (!is_folder) {
            break;
        }
        low[i] = nid;
        // A file hides what is below it.
        if (!is_folder)
            break;
    }
    return first;
}

// Looks a name up. It may have no node: then nothing is there.
static struct name *child(struct layerfs *fs, struct name *parent, const char *text, size_t length, int *err) {
    if (parent->node == NULL || !S_ISDIR(parent->node->mode)) {
        *err = parent->node == NULL ? _ENOENT : _ENOTDIR;
        return NULL;
    }
    for (struct name *name = fs->names[bucket(parent, text, length)]; name != NULL; name = name->next) {
        if (name->parent == parent && name->length == length && memcmp(name->text, text, length) == 0)
            return name;
    }
    struct node *folder = parent->node, *node = NULL;
    bool is_known = false;
    if (folder->saved) {
        sqlite3_stmt *s = fs->sql[GET_NAME];
        sqlite3_bind_int64(s, 1, (int64_t) folder->ino);
        sqlite3_bind_blob(s, 2, text, (int) length, SQLITE_STATIC);
        int result = sqlite3_step(s);
        uint64_t ino = result == SQLITE_ROW ? (uint64_t) sqlite3_column_int64(s, 0) : 0;
        sqlite3_reset(s);
        sqlite3_clear_bindings(s);
        if (result != SQLITE_ROW && result != SQLITE_DONE) {
            *err = db_error(fs);
            return NULL;
        }
        is_known = result == SQLITE_ROW;
        // A 0 stands for one of an image's that is gone.
        if (ino != 0 && (node = node_get(fs, ino, err)) == NULL)
            return NULL;
    }
    if (!is_known) {
        uint64_t low[LAYERFS_IMAGES] = {0};
        unsigned image = 0;
        uint64_t nid = find_lower(fs, folder, text, length, low, &image);
        if (nid != 0) {
            if ((node = node_get(fs, IMAGE_INO(image, nid), err)) == NULL)
                return NULL;
            if (!node->saved)
                memcpy(node->low, low, sizeof(low));
        }
    }
    struct name *name = name_new(fs, parent, text, length, node);
    if (name == NULL)
        *err = _ENOMEM;
    return name;
}

// `path` is normalized. With `last`, stops at the folder and says what its last name is.
static struct name *walk(struct layerfs *fs, const char *path, const char **last, int *err) {
    struct name *name = fs->root;
    *err = 0;
    while (*path == '/') {
        const char *text = path + 1, *stop = strchr(text, '/');
        size_t length = stop != NULL ? (size_t) (stop - text) : strlen(text);
        if (length > NAME_MAX) {
            *err = _ENAMETOOLONG;
            return NULL;
        }
        if (last != NULL && stop == NULL) {
            *last = text;
            break;
        }
        name = child(fs, name, text, length, err);
        if (name != NULL && name->node == NULL && (stop != NULL || last == NULL))
            *err = _ENOENT;
        if (*err < 0)
            return NULL;
        path = text + length;
    }
    if (last != NULL && !S_ISDIR(name->node->mode)) {
        *err = _ENOTDIR;
        return NULL;
    }
    return name;
}

static struct name *walk_child(struct layerfs *fs, const char *path, struct name **parent, int *err) {
    const char *last = NULL;
    *parent = walk(fs, path, &last, err);
    if (*parent == NULL)
        return NULL;
    if (last == NULL) { // the root itself
        *err = _EBUSY;
        return NULL;
    }
    return child(fs, *parent, last, strlen(last), err);
}

// ==== Changes. All in a transaction, with fs->lock. ====


static int touch(struct layerfs *fs, struct node *folder) {
    lock(&folder->lock);
    folder->mtime = folder->ctime = now();
    int err = put_node(fs, folder);
    unlock(&folder->lock);
    return err;
}

// Takes a name out of the database, and out of the images' folder.
static int cut(struct layerfs *fs, struct name *name) {
    uint64_t low[LAYERFS_IMAGES] = {0};
    unsigned image;
    struct node *folder = name->parent->node;
    int err = save(fs, name->parent);
    if (err < 0)
        return err;
    if (find_lower(fs, folder, name->text, name->length, low, &image) != 0)
        return put_name(fs, folder->ino, name->text, name->length, 0);
    sqlite3_stmt *s = fs->sql[DROP_NAME];
    sqlite3_bind_int64(s, 1, (int64_t) folder->ino);
    sqlite3_bind_blob(s, 2, name->text, (int) name->length, SQLITE_STATIC);
    return run(fs, DROP_NAME);
}

// One name less.
static int unlink_node(struct layerfs *fs, struct node *node) {
    lock(&node->lock);
    node->nlink--;
    node->ctime = now();
    int err = 0;
    if (node->nlink > 0 || node->opens > 0)
        err = node->nlink > 0 || node->saved ? put_node(fs, node) : 0;
    else if (node->saved)
        err = erase(fs, node);
    if (err < 0)
        node->nlink++;
    unlock(&node->lock);
    return err;
}

// After the transaction: the last name went, and nobody has it open.
static void unlinked(struct layerfs *fs, struct node *node) {
    if (node->nlink == 0 && node->opens == 0)
        erase_file(fs, node);
}

static struct node *make(struct layerfs *fs, struct name *name, mode_t_ mode, dev_t_ dev, const char *content, size_t size, int *err) {
    struct node *node = node_new(fs->next_ino);
    if (node == NULL) {
        *err = _ENOMEM;
        return NULL;
    }
    node->mode = mode;
    node->uid = current->euid;
    node->gid = current->egid;
    struct node *folder = name->parent->node;
    if (folder->mode & S_ISGID) {
        node->gid = folder->gid;
        if (S_ISDIR(mode))
            node->mode |= S_ISGID;
    }
    node->rdev = dev;
    node->nlink = 1;
    node->atime = node->mtime = node->ctime = now();
    bool has_content = S_ISREG(mode) || S_ISLNK(mode);
    node->place = S_ISFIFO(mode) ? IN_FILE : IN_DB;
    if (has_content) {
        if ((node->content = malloc(size + 1)) == NULL) {
            node_free(node);
            *err = _ENOMEM;
            return NULL;
        }
        if (size > 0)
            memcpy(node->content, content, size);
        node->size = size;
        node->room = size + 1;
    }
    *err = begin(fs);
    if (*err == 0) {
        *err = save(fs, name->parent);
        if (*err == 0)
            *err = put_node(fs, node);
        if (*err == 0 && has_content)
            *err = put_content(fs, node);
        if (*err == 0)
            *err = put_name(fs, name->parent->node->ino, name->text, name->length, node->ino);
        if (*err == 0)
            *err = touch(fs, name->parent->node);
        *err = end(fs, *err);
    }
    if (*err < 0) {
        node_free(node);
        return NULL;
    }
    fs->next_ino++;
    node_keep(fs, node);
    node_ref(node);
    name->node = node;
    return node;
}

// The host writes where the guest may not (layerfs_put).
static __thread bool is_host;
static bool is_readonly(struct mount *mount) { return mount->flags & MS_READONLY_ && !is_host; }

// ==== Folders ====

static bool snapshot_add(struct snapshot *list, uint64_t ino, unsigned rank, const char *text, size_t length) {
    if (list->count == list->room) {
        size_t room = list->room ? list->room * 2 : 32;
        struct entry *more = realloc(list->entries, room * sizeof(*more));
        if (more == NULL)
            return false;
        list->entries = more;
        list->room = room;
    }
    char *copy = malloc(length + 1);
    if (copy == NULL)
        return false;
    memcpy(copy, text, length);
    copy[length] = '\0';
    list->entries[list->count++] = (struct entry) {.ino = ino, .rank = rank, .text = copy};
    return true;
}

static int snapshot_order(const void *a, const void *b) {
    const struct entry *x = a, *y = b;
    int order = strcmp(x->text, y->text);
    return order != 0 ? order : (int) x->rank - (int) y->rank;
}

static void snapshot_free(struct snapshot *list) {
    if (list == NULL)
        return;
    for (size_t i = 0; i < list->count; i++)
        free(list->entries[i].text);
    free(list->entries);
    free(list);
}

struct lister { struct snapshot *list; unsigned image; bool ok; };

static bool list_lower(void *context, const struct erofs_entry *entry) {
    struct lister *lister = context;
    lister->ok = snapshot_add(lister->list, IMAGE_INO(lister->image, entry->nid), lister->image + 1, entry->name, entry->length);
    return lister->ok;
}

// Everything in a folder, each name once, in order. With fs->lock.
static struct snapshot *list_folder(struct layerfs *fs, struct node *folder) {
    struct snapshot *list = calloc(1, sizeof(struct snapshot));
    if (list == NULL)
        return NULL;
    bool ok = true;
    if (folder->saved) {
        sqlite3_stmt *s = fs->sql[LIST_NAMES];
        sqlite3_bind_int64(s, 1, (int64_t) folder->ino);
        while (ok && sqlite3_step(s) == SQLITE_ROW)
            ok = snapshot_add(list, (uint64_t) sqlite3_column_int64(s, 1), 0, sqlite3_column_blob(s, 0), (size_t) sqlite3_column_bytes(s, 0));
        sqlite3_reset(s);
    }
    for (unsigned i = 0; ok && i < fs->images; i++) {
        if (folder->low[i] == 0)
            continue;
        struct lister lister = {.list = list, .image = i, .ok = true};
        erofs_list(&fs->image[i], folder->low[i], list_lower, &lister);
        ok = lister.ok;
    }
    if (!ok) {
        snapshot_free(list);
        return NULL;
    }
    qsort(list->entries, list->count, sizeof(*list->entries), snapshot_order);
    // Of each name the uppermost counts, and one that is gone there is gone.
    size_t kept = 0;
    const char *last = NULL;
    char before[NAME_MAX + 1];
    for (size_t i = 0; i < list->count; i++) {
        struct entry entry = list->entries[i];
        bool again = last != NULL && strcmp(entry.text, last) == 0;
        if (!again) {
            snprintf(before, sizeof(before), "%s", entry.text);
            last = before;
        }
        if (again || entry.ino == 0)
            free(entry.text);
        else
            list->entries[kept++] = entry;
    }
    list->count = kept;
    return list;
}

static int is_empty(struct layerfs *fs, struct node *folder) {
    struct snapshot *list = list_folder(fs, folder);
    int result = list == NULL ? _ENOMEM : list->count == 0 ? 0 : _ENOTEMPTY;
    snapshot_free(list);
    return result;
}

// ==== File system operations ====

static const struct fd_ops layerfs_fdops;
// A pipe: a real one, but not taken for a host file (sys_fstat has a short way for those).
static struct fd_ops pipe_fdops;

static void fill(struct layerfs *fs, struct node *node, struct statbuf *stat) {
    lock(&node->lock);
    struct timespec atime = node->atime, mtime = node->mtime, ctime = node->ctime;
    uint64_t size = S_ISDIR(node->mode) ? 4096 : node->size;
    uint64_t blocks = (size + 511) / 512;
    if (S_ISREG(node->mode) && node->place == IN_FILE) {
        struct stat host;
        char text[32];
        data_name(text, sizeof(text), node->ino);
        if ((node->host >= 0 ? fstat(node->host, &host) : fstatat(fs->data, text, &host, 0)) == 0) {
            size = (uint64_t) host.st_size;
            blocks = (uint64_t) host.st_blocks;
#if defined(__APPLE__)
            atime = host.st_atimespec;
            mtime = host.st_mtimespec;
#else
            atime = host.st_atim;
            mtime = host.st_mtim;
#endif
            if (ns(mtime) > ns(ctime))
                ctime = mtime;
        }
    }
    *stat = (struct statbuf) {
        .dev = fs->dev, .inode = node->ino, .mode = node->mode, .nlink = node->nlink, .uid = node->uid, .gid = node->gid, .rdev = node->rdev,
        .size = size, .blksize = 4096, .blocks = blocks,
        .atime = (dword_t) atime.tv_sec, .atime_nsec = (dword_t) atime.tv_nsec, .mtime = (dword_t) mtime.tv_sec, .mtime_nsec = (dword_t) mtime.tv_nsec,
        .ctime = (dword_t) ctime.tv_sec, .ctime_nsec = (dword_t) ctime.tv_nsec,
    };
    unlock(&node->lock);
}

static int layerfs_stat(struct mount *mount, const char *path, struct statbuf *stat) {
    struct layerfs *fs = of(mount);
    int err;
    enter(fs);
    struct name *name = walk(fs, path, NULL, &err);
    if (name != NULL)
        fill(fs, name->node, stat);
    leave(fs);
    return err;
}

static int layerfs_fstat(struct fd *fd, struct statbuf *stat) {
    struct open *open = fd->fs_data;
    fill(of(fd->mount), open->node, stat);
    return 0;
}

static struct fd *layerfs_open(struct mount *mount, const char *path, int flags, int mode) {
    struct layerfs *fs = of(mount);
    bool writes = flags & (O_WRONLY_ | O_RDWR_);
    if (is_readonly(mount) && (writes || flags & O_TRUNC_))
        return ERR_PTR(_EROFS);
    int err = 0;
    struct open *open = calloc(1, sizeof(struct open));
    struct fd *fd = fd_create(&layerfs_fdops);
    if (open == NULL || fd == NULL) {
        free(open);
        if (fd != NULL)
            fd_close(fd);
        return ERR_PTR(_ENOMEM);
    }
    fd->real_fd = -1;
    enter(fs);
    struct name *name, *parent;
    if (flags & O_CREAT_ && *path != '\0') {
        name = walk_child(fs, path, &parent, &err);
        if (name != NULL && name->node != NULL && flags & O_EXCL_)
            err = _EEXIST;
        else if (name != NULL && name->node == NULL)
            err = is_readonly(mount) ? _EROFS : make(fs, name, S_IFREG | (mode & 07777), 0, NULL, 0, &err) == NULL ? err : 0;
    } else {
        name = walk(fs, path, NULL, &err);
    }
    struct node *node = err == 0 ? name->node : NULL;
    if (err == 0 && S_ISDIR(node->mode) && writes)
        err = _EISDIR;
    if (err == 0 && S_ISREG(node->mode)) {
        if (writes || flags & O_TRUNC_)
            err = keep(fs, name);
        lock(&node->lock);
        if (err < 0)
            ;
        else if (flags & O_TRUNC_)
            err = resize(fs, node, 0);
        else if (writes)
            err = own(fs, node, UINT64_MAX);
        if (err == 0)
            err = node->place == IN_FILE ? open_file(fs, node, 0) : load(fs, node);
        unlock(&node->lock);
    }
    if (err == 0) {
        name_ref(fs, name);
        node_ref(node);
        node->opens++;
        open->name = name;
        open->node = node;
        open->writes = writes;
        open->reads = !(flags & O_WRONLY_);
        fd->fs_data = open;
    }
    leave(fs);
    if (err == 0 && S_ISFIFO(node->mode)) {
        // A real one, and opening it waits for the other end.
        char text[32];
        data_name(text, sizeof(text), node->ino);
        int host_flags = (flags & O_RDWR_ ? O_RDWR : flags & O_WRONLY_ ? O_WRONLY : O_RDONLY) | (flags & O_NONBLOCK_ ? O_NONBLOCK : 0);
        fd->real_fd = openat(fs->data, text, host_flags | O_CLOEXEC);
        if (fd->real_fd < 0)
            err = errno_map();
        else
            fd->ops = &pipe_fdops;
    }
    if (err < 0) {
        if (fd->fs_data != NULL) {
            fd->mount = mount;
            layerfs.close(fd);
            fd->mount = NULL;
        } else {
            free(open);
        }
        fd_close(fd);
        return ERR_PTR(err);
    }
    return fd;
}

static int layerfs_close(struct fd *fd) {
    struct layerfs *fs = of(fd->mount);
    struct open *open = fd->fs_data;
    struct node *node = open->node;
    int proxy = atomic_load(&fd->flock_proxy);
    if (proxy != 0 && fd->ops != &pipe_fdops)
        close(proxy - 1); // its flock goes with it
    int err = 0;
    enter(fs);
    if (--node->opens == 0) {
        lock(&node->lock);
        if (node->nlink == 0) {
            err = begin(fs);
            if (err == 0)
                err = end(fs, node->saved ? erase(fs, node) : 0);
            erase_file(fs, node);
        } else {
            err = write_back(fs, node);
        }
        if (node->host >= 0) {
            close(node->host);
            node->host = -1;
        }
        if (S_ISREG(node->mode) && !node->changed && !fs->in_memory) {
            free(node->content);
            node->content = NULL;
        }
        unlock(&node->lock);
    }
    node_unref(fs, node);
    name_unref(fs, open->name);
    leave(fs);
    snapshot_free(open->list);
    free(open);
    fd->fs_data = NULL;
    return err;
}

static ssize_t layerfs_readlink(struct mount *mount, const char *path, char *buf, size_t size) {
    struct layerfs *fs = of(mount);
    int err;
    ssize_t result = 0;
    enter(fs);
    struct name *name = walk(fs, path, NULL, &err);
    if (name != NULL && !S_ISLNK(name->node->mode))
        err = _EINVAL;
    if (err == 0) {
        struct node *node = name->node;
        lock(&node->lock);
        if (node->place == IN_IMAGE) {
            struct erofs_node low;
            const struct erofs *image = lower(fs, node, &low);
            result = image != NULL ? (ssize_t) erofs_read(image, &low, buf, size, 0) : _EIO;
        } else if ((err = load(fs, node)) == 0) {
            result = (ssize_t) (node->size < size ? node->size : size);
            memcpy(buf, node->content, (size_t) result);
        }
        unlock(&node->lock);
    }
    leave(fs);
    return err < 0 ? err : result;
}

static int add(struct mount *mount, const char *path, mode_t_ mode, dev_t_ dev, const char *content, size_t size) {
    struct layerfs *fs = of(mount);
    if (is_readonly(mount))
        return _EROFS;
    if (S_ISFIFO(mode) && fs->in_memory)
        return _EPERM;
    int err;
    enter(fs);
    struct name *parent, *name = walk_child(fs, path, &parent, &err);
    if (err == _EBUSY || (name != NULL && name->node != NULL))
        err = _EEXIST;
    if (err == 0 && S_ISFIFO(mode)) {
        char text[32];
        data_name(text, sizeof(text), fs->next_ino);
        if (mkfifoat(fs->data, text, 0600) < 0)
            err = errno_map();
    }
    if (err == 0)
        make(fs, name, mode, dev, content, size, &err);
    leave(fs);
    return err;
}

static int layerfs_mkdir(struct mount *mount, const char *path, mode_t_ mode) { return add(mount, path, S_IFDIR | (mode & 07777), 0, NULL, 0); }
static int layerfs_mknod(struct mount *mount, const char *path, mode_t_ mode, dev_t_ dev) {
    if ((mode & S_IFMT) == 0)
        mode |= S_IFREG;
    return add(mount, path, mode, S_ISCHR(mode) || S_ISBLK(mode) ? dev : 0, NULL, 0);
}
static int layerfs_symlink(struct mount *mount, const char *target, const char *link) {
    return add(mount, link, S_IFLNK | 0777, 0, target, strlen(target));
}

static int layerfs_link(struct mount *mount, const char *src, const char *dst) {
    struct layerfs *fs = of(mount);
    if (is_readonly(mount))
        return _EROFS;
    int err;
    enter(fs);
    struct name *from = walk(fs, src, NULL, &err), *parent, *to = err == 0 ? walk_child(fs, dst, &parent, &err) : NULL;
    if (err == 0 && to->node != NULL)
        err = _EEXIST;
    if (err == 0 && S_ISDIR(from->node->mode))
        err = _EPERM;
    if (err == 0)
        err = keep(fs, from);
    if (err == 0 && (err = begin(fs)) == 0) {
        struct node *node = from->node;
        lock(&node->lock);
        node->nlink++;
        node->ctime = now();
        err = put_node(fs, node);
        if (err == 0)
            err = save(fs, parent);
        if (err == 0)
            err = put_name(fs, parent->node->ino, to->text, to->length, node->ino);
        if (err == 0)
            err = touch(fs, parent->node);
        err = end(fs, err);
        if (err < 0)
            node->nlink--;
        unlock(&node->lock);
        if (err == 0) {
            node_ref(node);
            to->node = node;
        }
    }
    leave(fs);
    return err;
}

static int remove_name(struct mount *mount, const char *path, bool folder) {
    struct layerfs *fs = of(mount);
    if (is_readonly(mount))
        return _EROFS;
    int err;
    enter(fs);
    struct name *parent, *name = walk_child(fs, path, &parent, &err);
    if (err == 0 && name->node == NULL)
        err = _ENOENT;
    if (err == 0 && S_ISDIR(name->node->mode) != folder)
        err = folder ? _ENOTDIR : _EISDIR;
    if (err == 0 && folder)
        err = is_empty(fs, name->node);
    if (err == 0 && (err = begin(fs)) == 0) {
        struct node *node = name->node;
        err = cut(fs, name);
        if (err == 0)
            err = touch(fs, parent->node);
        if (err == 0)
            err = unlink_node(fs, node);
        err = end(fs, err);
        if (err == 0) {
            unlinked(fs, node);
            name_forget(fs, name);
        }
    }
    leave(fs);
    return err;
}

static int layerfs_unlink(struct mount *mount, const char *path) { return remove_name(mount, path, false); }
static int layerfs_rmdir(struct mount *mount, const char *path) { return remove_name(mount, path, true); }

static int layerfs_rename(struct mount *mount, const char *src, const char *dst) {
    struct layerfs *fs = of(mount);
    if (is_readonly(mount))
        return _EROFS;
    int err;
    enter(fs);
    struct name *old, *new, *from = walk_child(fs, src, &old, &err), *to = err == 0 ? walk_child(fs, dst, &new, &err) : NULL;
    if (err == 0 && from->node == NULL)
        err = _ENOENT;
    // Two names of one file: both stay.
    if (err < 0 || from == to || from->node == to->node)
        goto out;
    struct node *node = from->node, *replaced = to->node;
    bool is_folder = S_ISDIR(node->mode);
    for (struct name *name = new; is_folder && name != NULL; name = name->parent) {
        if (name == from) {
            err = _EINVAL;
            goto out;
        }
    }
    // Onto a folder it is in.
    for (struct name *name = old; name != NULL; name = name->parent) {
        if (name == to) {
            err = _ENOTEMPTY;
            goto out;
        }
    }
    if (replaced != NULL) {
        if (is_folder && !S_ISDIR(replaced->mode))
            err = _ENOTDIR;
        else if (!is_folder && S_ISDIR(replaced->mode))
            err = _EISDIR;
        else if (is_folder)
            err = is_empty(fs, replaced);
        if (err < 0)
            goto out;
    }
    if ((err = begin(fs)) < 0)
        goto out;
    // A folder takes what it is in the images along.
    if (is_folder)
        err = save(fs, from);
    if (err == 0)
        err = save(fs, new);
    if (err == 0)
        err = cut(fs, from);
    if (err == 0)
        err = put_name(fs, new->node->ino, to->text, to->length, node->ino);
    if (err == 0)
        err = touch(fs, old->node);
    if (err == 0 && new != old)
        err = touch(fs, new->node);
    if (err == 0 && replaced != NULL)
        err = unlink_node(fs, replaced);
    char *text = err == 0 ? strdup(to->text) : NULL;
    if (err == 0 && text == NULL)
        err = _ENOMEM;
    err = end(fs, err);
    if (err < 0) {
        free(text);
        goto out;
    }
    if (replaced != NULL)
        unlinked(fs, replaced);
    unsigned length = to->length;
    name_ref(fs, new);
    name_forget(fs, to);
    name_hide(fs, from);
    free(from->text);
    from->text = text;
    from->length = length;
    from->parent = new;
    name_unref(fs, old);
    name_show(fs, from);
out:
    leave(fs);
    return err;
}

// A new owner does not get the old one's rights.
static uint32_t without_ids(uint32_t mode) {
    if (!S_ISREG(mode))
        return mode;
    return mode & ~(S_ISUID | (mode & S_IXGRP ? S_ISGID : 0));
}

static int change(struct mount *mount, struct name *name, struct node *node, struct attr attr) {
    struct layerfs *fs = of(mount);
    int err = name->gone ? 0 : keep(fs, name);
    if (err < 0)
        return err;
    lock(&node->lock);
    if (attr.type == attr_size) {
        err = S_ISDIR(node->mode) ? _EISDIR : !S_ISREG(node->mode) ? _EINVAL : resize(fs, node, (uint64_t) attr.size);
    } else {
        struct { uint32_t mode, uid, gid; struct timespec ctime; } before = {node->mode, node->uid, node->gid, node->ctime};
        switch (attr.type) {
            case attr_uid: node->uid = attr.uid; node->mode = without_ids(node->mode); break;
            case attr_gid: node->gid = attr.gid; node->mode = without_ids(node->mode); break;
            case attr_mode: node->mode = (node->mode & S_IFMT) | (attr.mode & 07777); break;
            default: break;
        }
        node->ctime = now();
        if ((err = put(fs, node)) < 0) {
            node->mode = before.mode;
            node->uid = before.uid;
            node->gid = before.gid;
            node->ctime = before.ctime;
        }
    }
    unlock(&node->lock);
    return err;
}

static int layerfs_setattr(struct mount *mount, const char *path, struct attr attr) {
    if (is_readonly(mount))
        return _EROFS;
    int err;
    enter(of(mount));
    struct name *name = walk(of(mount), path, NULL, &err);
    if (name != NULL)
        err = change(mount, name, name->node, attr);
    leave(of(mount));
    return err;
}

static int layerfs_fsetattr(struct fd *fd, struct attr attr) {
    if (is_readonly(fd->mount))
        return _EROFS;
    enter(of(fd->mount));
    struct open *open = fd->fs_data;
    int err = attr.type == attr_size && !open->writes ? _EINVAL : change(fd->mount, open->name, open->node, attr);
    leave(of(fd->mount));
    return err;
}

// As Linux has them.
#define UTIME_NOW_ ((1L << 30) - 1)
#define UTIME_OMIT_ ((1L << 30) - 2)

static int layerfs_utime(struct mount *mount, const char *path, struct timespec atime, struct timespec mtime) {
    struct layerfs *fs = of(mount);
    if (is_readonly(mount))
        return _EROFS;
    int err;
    enter(fs);
    struct name *name = walk(fs, path, NULL, &err);
    if (name != NULL && (err = keep(fs, name)) == 0) {
        struct node *node = name->node;
        struct timespec t = now();
        lock(&node->lock);
        bool in_file = S_ISREG(node->mode) && node->place == IN_FILE;
        struct timespec times[2] = {atime, mtime};
        struct timespec *own[2] = {&node->atime, &node->mtime};
        for (int i = 0; i < 2; i++) {
            bool omit = times[i].tv_nsec == UTIME_OMIT_;
            if (times[i].tv_nsec == UTIME_NOW_)
                times[i] = t;
            if (!omit)
                *own[i] = times[i];
            else
                times[i].tv_nsec = UTIME_OMIT;
        }
        node->ctime = t;
        if (in_file) {
            char text[32];
            data_name(text, sizeof(text), node->ino);
            if (utimensat(fs->data, text, times, 0) < 0)
                err = errno_map();
        }
        if (err == 0)
            err = put(fs, node);
        unlock(&node->lock);
    }
    leave(fs);
    return err;
}

static int layerfs_getpath(struct fd *fd, char *buf) {
    struct layerfs *fs = of(fd->mount);
    char *p = buf + MAX_PATH - 1;
    int err = 0;
    bool gone = false;
    *p = '\0';
    enter(fs);
    for (struct name *name = ((struct open *) fd->fs_data)->name; name->parent != NULL; name = name->parent) {
        gone |= name->gone;
        if (p - buf < (ptrdiff_t) name->length + 1 + 16) {
            err = _ENAMETOOLONG;
            break;
        }
        p -= name->length;
        memcpy(p, name->text, name->length);
        *--p = '/';
    }
    leave(fs);
    memmove(buf, p, strlen(p) + 1);
    if (gone)
        strcat(buf, " (deleted)");
    return err;
}

static int layerfs_statfs(struct mount *mount, struct statfsbuf *stat) {
    struct layerfs *fs = of(mount);
    stat->bsize = stat->frsize = 4096;
    stat->namelen = NAME_MAX;
    struct statvfs host;
    if (!fs->in_memory && fstatvfs(fs->dir, &host) == 0) {
        uint64_t unit = host.f_frsize;
        stat->blocks = host.f_blocks * unit / 4096;
        stat->bfree = host.f_bfree * unit / 4096;
        stat->bavail = host.f_bavail * unit / 4096;
        stat->files = host.f_files;
        stat->ffree = host.f_ffree;
    }
    return 0;
}

static int layerfs_flock(struct fd *fd, int operation) {
    struct layerfs *fs = of(fd->mount);
    struct stat st = {0};
    if (!fs->in_memory)
        fstat(fs->dir, &st);
    return realfs_flock_as(fd, st.st_ino ^ (uint64_t) (uintptr_t) (fs->in_memory ? fs : NULL), ((struct open *) fd->fs_data)->node->ino, operation);
}

// ==== Descriptor operations ====

static ssize_t read_at(struct layerfs *fs, struct node *node, void *buf, size_t size, uint64_t at) {
    // With node->lock.
    if (node->place == IN_IMAGE) {
        struct erofs_node low;
        const struct erofs *image = lower(fs, node, &low);
        return image != NULL ? (ssize_t) erofs_read(image, &low, buf, size, at) : _EIO;
    }
    if (node->place == IN_DB) {
        if (at >= node->size)
            return 0;
        if (size > node->size - at)
            size = node->size - at;
        memcpy(buf, node->content + at, size);
        return (ssize_t) size;
    }
    ssize_t n;
    do {
        n = pread(node->host, buf, size, (off_t) at);
    } while (n < 0 && errno == EINTR);
    return n < 0 ? errno_map() : n;
}

static ssize_t layerfs_read(struct fd *fd, void *buf, size_t size) {
    struct open *open = fd->fs_data;
    struct node *node = open->node;
    if (!open->reads)
        return _EBADF;
    if (S_ISDIR(node->mode))
        return _EISDIR;
    lock(&node->lock);
    ssize_t n = read_at(of(fd->mount), node, buf, size, fd->offset);
    if (n > 0)
        fd->offset += (unsigned long) n;
    unlock(&node->lock);
    return n;
}

static ssize_t layerfs_pread(struct fd *fd, void *buf, size_t size, off_t at) {
    struct open *open = fd->fs_data;
    struct node *node = open->node;
    if (!open->reads)
        return _EBADF;
    if (S_ISDIR(node->mode))
        return _EISDIR;
    lock(&node->lock);
    // A file of the host's stays one while it is open: several may read it at once.
    int host = node->place == IN_FILE ? node->host : -1;
    ssize_t n = host < 0 ? read_at(of(fd->mount), node, buf, size, (uint64_t) at) : 0;
    unlock(&node->lock);
    if (host < 0)
        return n;
    do {
        n = pread(host, buf, size, at);
    } while (n < 0 && errno == EINTR);
    return n < 0 ? errno_map() : n;
}

// - at: NULL: where the descriptor is. One that appends writes at the end, also when told where (as Linux does).
static ssize_t write_at(struct fd *fd, const void *buf, size_t size, const off_t *at) {
    struct layerfs *fs = of(fd->mount);
    struct node *node = ((struct open *) fd->fs_data)->node;
    if (!((struct open *) fd->fs_data)->writes)
        return _EBADF;
    if (size == 0)
        return 0;
    ssize_t n;
    bool stale = false;
    for (;;) {
        lock(&node->lock);
        uint64_t offset = at != NULL ? (uint64_t) *at : fd->offset;
        if (fd->flags & O_APPEND_) {
            struct stat host;
            offset = node->size;
            if (node->place == IN_FILE && fstat(node->host, &host) == 0)
                offset = (uint64_t) host.st_size;
        }
        if (node->place == IN_DB) {
            uint64_t end = offset + size;
            if (end > LAYERFS_SMALL && !fs->in_memory) {
                // It has outgrown the database.
                unlock(&node->lock);
                enter(fs);
                lock(&node->lock);
                int err = to_file(fs, node);
                unlock(&node->lock);
                leave(fs);
                if (err < 0)
                    return err;
                continue;
            }
            if (end + 1 > node->room) {
                size_t room = end + 1 > node->room * 2 ? end + 1 : node->room * 2;
                char *more = realloc(node->content, room);
                if (more == NULL) {
                    unlock(&node->lock);
                    return _ENOMEM;
                }
                node->content = more;
                node->room = room;
            }
            if (offset > node->size)
                memset(node->content + node->size, 0, offset - node->size);
            memcpy(node->content + offset, buf, size);
            if (end > node->size)
                node->size = end;
            node->mtime = node->ctime = now();
            if (!node->changed)
                node->changed_since = ns(node->mtime);
            node->changed = true;
            stale = ns(node->mtime) - node->changed_since > WRITE_BACK_NS;
            n = (ssize_t) size;
        } else if (node->place == IN_FILE) {
            do {
                n = pwrite(node->host, buf, size, (off_t) offset);
            } while (n < 0 && errno == EINTR);
            if (n < 0)
                n = errno_map();
        } else {
            n = _EBADF; // not opened to write
        }
        if (n > 0 && at == NULL)
            fd->offset = offset + (uint64_t) n;
        unlock(&node->lock);
        break;
    }
    if (stale) {
        enter(fs);
        lock(&node->lock);
        write_back(fs, node);
        unlock(&node->lock);
        leave(fs);
    }
    return n;
}

static ssize_t layerfs_write(struct fd *fd, const void *buf, size_t size) { return write_at(fd, buf, size, NULL); }
static ssize_t layerfs_pwrite(struct fd *fd, const void *buf, size_t size, off_t at) { return write_at(fd, buf, size, &at); }

static uint64_t size_of(struct node *node) {
    struct stat host;
    return node->place == IN_FILE && node->host >= 0 && fstat(node->host, &host) == 0 ? (uint64_t) host.st_size : node->size;
}

static void layerfs_seekdir(struct fd *fd, unsigned long to) {
    struct open *open = fd->fs_data;
    if (to == 0) { // read anew
        snapshot_free(open->list);
        open->list = NULL;
    }
    fd->offset = to;
}

static off_t_ layerfs_lseek(struct fd *fd, off_t_ off, int whence) {
    struct node *node = ((struct open *) fd->fs_data)->node;
    if (S_ISDIR(node->mode)) {
        if (whence != LSEEK_SET || off < 0)
            return whence == LSEEK_CUR && off == 0 ? (off_t_) fd->offset : _EINVAL;
        layerfs_seekdir(fd, (unsigned long) off);
        return off;
    }
    if (whence == LSEEK_SET && off < 0)
        return _EINVAL;
    lock(&node->lock);
    int err = generic_seek(fd, off, whence, size_of(node));
    off_t_ result = err < 0 ? err : (off_t_) fd->offset;
    unlock(&node->lock);
    return result;
}

static int layerfs_readdir(struct fd *fd, struct dir_entry *entry) {
    struct layerfs *fs = of(fd->mount);
    struct open *open = fd->fs_data;
    struct node *node = open->node;
    if (!S_ISDIR(node->mode))
        return _ENOTDIR;
    if (open->list == NULL) {
        enter(fs);
        open->list = list_folder(fs, node);
        leave(fs);
        if (open->list == NULL)
            return _ENOMEM;
    }
    unsigned long at = fd->offset;
    if (at < 2) {
        struct name *parent = open->name->parent;
        entry->inode = at == 0 || parent == NULL || parent->node == NULL ? node->ino : parent->node->ino;
        strcpy(entry->name, at == 0 ? "." : "..");
    } else if (at - 2 < open->list->count) {
        entry->inode = open->list->entries[at - 2].ino;
        snprintf(entry->name, sizeof(entry->name), "%s", open->list->entries[at - 2].text);
    } else {
        return 0;
    }
    fd->offset++;
    return 1;
}

static unsigned long layerfs_telldir(struct fd *fd) { return fd->offset; }

static int layerfs_mmap(struct fd *fd, struct mem *mem, page_t start, pages_t pages, off_t offset, int prot, int flags) {
    struct layerfs *fs = of(fd->mount);
    struct open *open = fd->fs_data;
    struct node *node = open->node;
    if (!S_ISREG(node->mode))
        return _ENODEV;
    if (!open->reads || (flags & MMAP_SHARED && prot & P_WRITE && !open->writes))
        return _EACCES;
    if (node->place == IN_IMAGE) {
        struct erofs_node low;
        const struct erofs *image = lower(fs, node, &low);
        if (image != NULL && low.tail_size == 0)
            return realfs_map(image->fd, (off_t) low.data, (off_t) low.size, mem, start, pages, offset, prot, flags);
    } else if (node->place == IN_DB && flags & MMAP_SHARED && !fs->in_memory) {
        // Others are to see what is written there.
        enter(fs);
        lock(&node->lock);
        int err = to_file(fs, node);
        unlock(&node->lock);
        leave(fs);
        if (err < 0)
            return err;
    }
    if (node->place == IN_FILE) {
        struct stat host;
        // The host does not say when it was written to that way.
        if (flags & MMAP_SHARED && prot & P_WRITE)
            futimens(node->host, (struct timespec[2]) {{.tv_nsec = UTIME_OMIT}, {.tv_nsec = UTIME_NOW}});
        return realfs_map(node->host, 0, fstat(node->host, &host) == 0 ? host.st_size : -1, mem, start, pages, offset, prot, flags);
    }
    if (flags & MMAP_SHARED && prot & P_WRITE)
        return _ENODEV;
    // A copy.
    size_t size = pages * PAGE_SIZE;
    char *memory = mmap(NULL, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
    if (memory == MAP_FAILED)
        return _ENOMEM;
    lock(&node->lock);
    ssize_t n = read_at(fs, node, memory, size, (uint64_t) offset);
    unlock(&node->lock);
    if (n < 0) {
        munmap(memory, size);
        return (int) n;
    }
    return pt_map(mem, start, pages, memory, 0, prot);
}

static int layerfs_poll(struct fd *UNUSED(fd)) { return POLLIN | POLLOUT; }

static ssize_t layerfs_ioctl_size(int cmd) { return cmd == FIONREAD_ ? (ssize_t) sizeof(dword_t) : -1; }

static int layerfs_ioctl(struct fd *fd, int cmd, void *arg) {
    if (cmd != FIONREAD_)
        return _ENOTTY;
    struct node *node = ((struct open *) fd->fs_data)->node;
    lock(&node->lock);
    uint64_t size = size_of(node);
    *(dword_t *) arg = size > fd->offset ? (dword_t) (size - fd->offset) : 0;
    unlock(&node->lock);
    return 0;
}

static int layerfs_fsync(struct fd *fd) {
    struct layerfs *fs = of(fd->mount);
    struct node *node = ((struct open *) fd->fs_data)->node;
    enter(fs);
    lock(&node->lock);
    int err = write_back(fs, node), host = node->place == IN_FILE ? node->host : -1;
    unlock(&node->lock);
    leave(fs);
    if (err == 0 && host >= 0 && fsync(host) < 0)
        err = errno_map();
    return err;
}

// ==== Mounting ====

static const char *const schema =
    "create table if not exists meta (key text primary key, value) without rowid;"
    // atime, mtime, ctime: ns since 1970. low: the nid in each image, 0 for none.
    "create table if not exists nodes (ino integer primary key, mode integer, uid integer, gid integer, rdev integer, nlink integer, size integer,"
    " atime integer, mtime integer, ctime integer, place integer, low blob);"
    "create table if not exists contents (ino integer primary key, data blob);"
    // ino 0: an image has one, and it is gone.
    "create table if not exists names (parent integer, name blob, ino integer, primary key (parent, name)) without rowid;";

static int64_t ask(sqlite3 *db, const char *sql, int64_t other) {
    sqlite3_stmt *s;
    if (sqlite3_prepare_v2(db, sql, -1, &s, NULL) != SQLITE_OK)
        return other;
    if (sqlite3_step(s) == SQLITE_ROW && sqlite3_column_type(s, 0) != SQLITE_NULL)
        other = sqlite3_column_int64(s, 0);
    sqlite3_finalize(s);
    return other;
}

static int open_db(const char *store, sqlite3 **db, bool make) {
    char path[PATH_MAX];
    if (snprintf(path, sizeof(path), "%s/fs.db", store) >= (int) sizeof(path))
        return _ENAMETOOLONG;
    int flags = make ? SQLITE_OPEN_READWRITE | SQLITE_OPEN_CREATE : SQLITE_OPEN_READWRITE;
    int result = sqlite3_open_v2(*store ? path : ":memory:", db, flags | SQLITE_OPEN_NOMUTEX, NULL);
    if (result == SQLITE_OK) {
        // The first one only counts for a new file. A commit survives the app's end; not each is forced to the disk.
        result = sqlite3_exec(*db, "pragma auto_vacuum=incremental; pragma page_size=8192; pragma journal_mode=wal; pragma synchronous=normal;"
                              "pragma locking_mode=exclusive; pragma cache_size=-4096; pragma temp_store=memory;", NULL, NULL, NULL);
    }
    if (result == SQLITE_OK)
        return 0;
    printk("layerfs: %s: %s\n", store, *db != NULL ? sqlite3_errmsg(*db) : "no memory");
    sqlite3_close(*db);
    *db = NULL;
    return result == SQLITE_FULL ? _ENOSPC : _EIO;
}

// What a sudden end left: files removed while they were open, and content nobody knows of.
static void clean(struct layerfs *fs) {
    sqlite3_exec(fs->db, "delete from contents where ino in (select ino from nodes where nlink = 0); delete from nodes where nlink = 0;", NULL, NULL, NULL);
    int copy = dup(fs->data);
    DIR *dir = copy >= 0 ? fdopendir(copy) : NULL;
    if (dir == NULL)
        return;
    sqlite3_stmt *s;
    if (sqlite3_prepare_v2(fs->db, "select 1 from nodes where ino = ? and place = ?", -1, &s, NULL) == SQLITE_OK) {
        for (struct dirent *entry; (entry = readdir(dir)) != NULL; ) {
            if (entry->d_name[0] == '.')
                continue;
            sqlite3_bind_int64(s, 1, (int64_t) strtoull(entry->d_name, NULL, 10));
            sqlite3_bind_int(s, 2, IN_FILE);
            if (sqlite3_step(s) == SQLITE_DONE)
                unlinkat(fs->data, entry->d_name, 0);
            sqlite3_reset(s);
        }
        sqlite3_finalize(s);
    }
    closedir(dir);
}

static void discard(struct layerfs *fs) {
    for (int i = 0; i < STATEMENTS; i++)
        sqlite3_finalize(fs->sql[i]);
    if (fs->db != NULL && !fs->in_memory)
        sqlite3_exec(fs->db, "pragma incremental_vacuum; pragma wal_checkpoint(truncate);", NULL, NULL, NULL);
    sqlite3_close(fs->db);
    for (unsigned i = 0; i < fs->images; i++)
        erofs_close(&fs->image[i]);
    if (fs->data >= 0)
        close(fs->data);
    if (fs->dir >= 0)
        close(fs->dir);
    free(fs);
}

static int layerfs_mount(struct mount *mount) {
    static _Atomic int number = 40;
    pipe_fdops = realfs_fdops;
    struct layerfs *fs = calloc(1, sizeof(struct layerfs));
    if (fs == NULL)
        return _ENOMEM;
    lock_init(&fs->lock);
    list_init(&fs->idle);
    fs->dir = fs->data = -1;
    fs->in_memory = mount->source[0] == '\0';
    fs->dev = dev_make(0, number++);
    int err = 0;
    uint64_t low[LAYERFS_IMAGES] = {0};
    for (const char *p = mount->info; err == 0 && *p != '\0'; ) {
        const char *stop = strchr(p, '\n');
        size_t length = stop != NULL ? (size_t) (stop - p) : strlen(p);
        char path[PATH_MAX];
        if (fs->images == LAYERFS_IMAGES || length >= sizeof(path)) {
            err = _EINVAL;
            break;
        }
        memcpy(path, p, length);
        path[length] = '\0';
        if ((err = erofs_open(&fs->image[fs->images], path)) == 0) {
            low[fs->images] = fs->image[fs->images].root;
            fs->images++;
        }
        p += length + (stop != NULL);
    }
    if (err == 0 && !fs->in_memory) {
        fs->dir = open(mount->source, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
        if (fs->dir < 0 || (mkdirat(fs->dir, "data", 0700) < 0 && errno != EEXIST) ||
                (fs->data = openat(fs->dir, "data", O_RDONLY | O_DIRECTORY | O_CLOEXEC)) < 0)
            err = errno_map();
    }
    if (err == 0)
        err = open_db(mount->source, &fs->db, true);
    if (err == 0 && sqlite3_exec(fs->db, schema, NULL, NULL, NULL) != SQLITE_OK)
        err = db_error(fs);
    for (int i = 0; err == 0 && i < STATEMENTS; i++) {
        if (sqlite3_prepare_v3(fs->db, statements[i], -1, SQLITE_PREPARE_PERSISTENT, &fs->sql[i], NULL) != SQLITE_OK)
            err = db_error(fs);
    }
    if (err == 0) {
        // Only its own numbers count, not those of files copied from an image.
        fs->next_ino = (uint64_t) ask(fs->db, "select max(ino) from nodes where ino < 1 << 48", 0) + 1;
        if (!fs->in_memory)
            clean(fs);
        struct node *root;
        if (fs->next_ino == ROOT_INO) {
            // New. The root looks as the uppermost image has it.
            struct erofs_node top = {.mode = S_IFDIR | 0755};
            if (fs->images > 0)
                erofs_stat(&fs->image[0], low[0], &top);
            if ((root = node_new(ROOT_INO)) == NULL) {
                err = _ENOMEM;
            } else {
                root->mode = top.mode;
                root->uid = top.uid;
                root->gid = top.gid;
                root->nlink = 1;
                root->atime = root->mtime = root->ctime = now();
                root->place = IN_DB;
                memcpy(root->low, low, sizeof(low));
                node_keep(fs, root);
                fs->next_ino++;
                err = put(fs, root);
            }
        } else {
            root = node_get(fs, ROOT_INO, &err);
        }
        if (err == 0 && (fs->root = name_new(fs, NULL, "", 0, root)) == NULL)
            err = _ENOMEM;
        if (err == 0)
            name_ref(fs, fs->root);
    }
    if (err < 0) {
        discard(fs);
        return err;
    }
    mount->data = fs;
    return 0;
}

static int layerfs_umount(struct mount *mount) {
    struct layerfs *fs = of(mount);
    // Nobody has anything open: all is written back. Leaves go first, then what was above them.
    while (fs->idle_count > 0)
        name_free(fs, list_first_entry(&fs->idle, struct name, idle));
    fs->root->gone = true;
    name_hide(fs, fs->root);
    name_unref(fs, fs->root);
    discard(fs);
    mount->data = NULL;
    return 0;
}

const struct fs_ops layerfs = {
    .name = "layer", .magic = 0x6c617972,
    .mount = layerfs_mount,
    .umount = layerfs_umount,
    .statfs = layerfs_statfs,

    .open = layerfs_open,
    .readlink = layerfs_readlink,
    .link = layerfs_link,
    .unlink = layerfs_unlink,
    .rmdir = layerfs_rmdir,
    .rename = layerfs_rename,
    .symlink = layerfs_symlink,
    .mknod = layerfs_mknod,
    .mkdir = layerfs_mkdir,

    .close = layerfs_close,
    .stat = layerfs_stat,
    .fstat = layerfs_fstat,
    .setattr = layerfs_setattr,
    .fsetattr = layerfs_fsetattr,
    .utime = layerfs_utime,
    .getpath = layerfs_getpath,
    .flock = layerfs_flock,
};

static const struct fd_ops layerfs_fdops = {
    .read = layerfs_read,
    .write = layerfs_write,
    .pread = layerfs_pread,
    .pwrite = layerfs_pwrite,
    .lseek = layerfs_lseek,
    .readdir = layerfs_readdir,
    .telldir = layerfs_telldir,
    .seekdir = layerfs_seekdir,
    .mmap = layerfs_mmap,
    .poll = layerfs_poll,
    .ioctl_size = layerfs_ioctl_size,
    .ioctl = layerfs_ioctl,
    .fsync = layerfs_fsync,
};

// ==== For the host ====

void layerfs_sync(struct mount *mount) {
    struct layerfs *fs = of(mount);
    enter(fs);
    for (int i = 0; i < NODE_BUCKETS; i++) {
        for (struct node *node = fs->nodes[i]; node != NULL; node = node->next) {
            lock(&node->lock);
            write_back(fs, node);
            unlock(&node->lock);
        }
    }
    // Gives some of the room of what was removed back.
    if (!fs->in_memory)
        sqlite3_exec(fs->db, "pragma incremental_vacuum(256)", NULL, NULL, NULL);
    leave(fs);
}

int layerfs_put(struct mount *mount, const char *path, const void *data, size_t size, unsigned mode) {
    int err = 0;
    is_host = true;
    if (data == NULL) {
        err = remove_name(mount, path, false);
        if (err == _EISDIR)
            err = remove_name(mount, path, true);
    } else {
        char folder[MAX_PATH];
        for (const char *p = strchr(path + 1, '/'); p != NULL && err == 0; p = strchr(p + 1, '/')) {
            snprintf(folder, sizeof(folder), "%.*s", (int) (p - path), path);
            err = layerfs_mkdir(mount, folder, 0755);
            if (err == _EEXIST)
                err = 0;
        }
        if (err == 0) {
            err = remove_name(mount, path, false);
            if (err == 0 || err == _ENOENT)
                err = add(mount, path, S_IFREG | (mode & 07777), 0, data, size);
        }
    }
    is_host = false;
    return err;
}

int layerfs_list(const char *store, bool (*each)(void *context, const char *path), void *context) {
    sqlite3 *db = NULL;
    int err = open_db(store, &db, false);
    if (err < 0)
        return err;
    sqlite3_stmt *files = NULL, *above = NULL;
    if (sqlite3_prepare_v2(db, "select n.parent, n.name from names n join nodes f on f.ino = n.ino where f.mode & 61440 <> 16384", -1, &files, NULL) != SQLITE_OK ||
            sqlite3_prepare_v2(db, "select parent, name from names where ino = ?", -1, &above, NULL) != SQLITE_OK)
        err = _EIO;
    while (err == 0 && sqlite3_step(files) == SQLITE_ROW) {
        char path[MAX_PATH], *p = path + sizeof(path) - 1;
        *p = '\0';
        int64_t parent = sqlite3_column_int64(files, 0);
        const void *name = sqlite3_column_blob(files, 1);
        int length = sqlite3_column_bytes(files, 1);
        bool known = true;
        for (int depth = 0; known && depth < 256; depth++) {
            if (p - path < length + 2) {
                known = false;
                break;
            }
            p -= length;
            memcpy(p, name, (size_t) length);
            *--p = '/';
            if (parent == ROOT_INO)
                break;
            sqlite3_reset(above);
            sqlite3_bind_int64(above, 1, parent);
            if (sqlite3_step(above) != SQLITE_ROW) {
                known = false;
                break;
            }
            parent = sqlite3_column_int64(above, 0);
            name = sqlite3_column_blob(above, 1);
            length = sqlite3_column_bytes(above, 1);
        }
        if (known && !each(context, p))
            break;
    }
    sqlite3_finalize(files);
    sqlite3_finalize(above);
    sqlite3_close(db);
    return err;
}
