#ifndef FS_FIFO_H
#define FS_FIFO_H

struct fd;
struct fd_ops;

// A pipe with a name (mkfifo). A file system keeps the name; what is written is in the kernel's memory only, from the first
// descriptor that opens it until the last one is closed. The host needs no such files, so it works on every host.
struct fifo;

struct fifo *fifo_new(void);
// Once nobody has it open.
void fifo_free(struct fifo *fifo);

// Makes `fd` an end of it, with the guest's flags. Waits for somebody to open the other end, unless O_NONBLOCK: then one that
// writes gets _ENXIO without a reader.
int fifo_open(struct fifo *fifo, struct fd *fd, int flags);
// Of an fd that was opened or failed to: before the fd is gone.
void fifo_close(struct fd *fd);

extern const struct fd_ops fifo_fdops;

#endif
