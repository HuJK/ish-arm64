#ifndef FS_VIDEO_H
#define FS_VIDEO_H

#include <stdbool.h>
#include <stdint.h>
#include "fs/dev.h"

// /dev/video0 and /dev/video1: what decodes and encodes video for a guest, with Linux's V4L2 interface for such devices
// (memory-to-memory, stateful). What the device does is the embedding app's; here is what only the kernel can do: copy
// what the pointers in a call point to, wait, map its buffers.

struct video_host {
    // Opens device `minor`. `wake` is to be called, by any thread that holds none of the host's locks, whenever another
    // answer of `ready`, or of a call that had nothing to give, may be due. NULL: not, and why (-errno of Linux).
    void *(*open)(int minor, void (*wake)(void *context), void *context, int *error);
    // No `wake` comes after it.
    void (*close)(void *session);
    // One ioctl with Linux's number and structure (64-bit), the pointers inside to memory of this process. -errno of Linux;
    // never waits: EAGAIN (VIDIOC_DQBUF) and ENOENT (VIDIOC_DQEVENT) when there is nothing yet.
    int (*ioctl)(void *session, uint32_t command, void *argument);
    // Which of poll()'s events there are.
    int (*ready)(void *session);
    // The memory of the buffer at `offset` that VIDIOC_QUERYBUF told; it stays until `release(owner)`, also after close.
    int (*map)(void *session, uint64_t offset, uint64_t size, void **memory, void (**release)(void *owner), void **owner);
};

// Once, before a guest runs. Without one, or for a container that is not allowed to, opening gives ENODEV.
void video_set_host(const struct video_host *host, bool (*allowed)(int container));

extern struct dev_ops video_dev;

#endif
