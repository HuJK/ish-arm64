#ifndef FS_FIFO_H
#define FS_FIFO_H

struct fd;
struct fd_ops;

// A pipe with a name (mkfifo), for every file system: that one only keeps the name and its S_IFIFO. What is written is in the
// kernel's memory, with the inode, from the first descriptor that opens it until the last one is closed. The host needs no
// such files, so it works on every host. Where the file behind a descriptor is a named pipe of the host's (realfs), it is
// that one, which programs of the host may have open, too.
struct fifo;

// Makes `fd`, which has its inode, an end of the pipe, with the guest's flags. Waits for somebody to open the other end,
// unless O_NONBLOCK: then one that writes gets _ENXIO without a reader.
int fifo_open(struct fd *fd, int flags);
// Once nobody has it open.
void fifo_free(struct fifo *fifo);

#endif
