// Named pipes (mkfifo): whoever opens one end waits for the other, what is written comes out in order and is gone with the
// last descriptor, and the name may go or get a second one meanwhile. Argument: a folder of the file system to test (/tmp).
// Passes on Linux; prints "N passed, M failed". Not for `ish -r` on macOS: there the pipes are the host's, which differ.
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static int passed, failed;
static void check(const char *what, int ok) { printf("%-52s %s\n", what, ok ? "ok" : "FAIL"); fflush(stdout); ok ? passed++ : failed++; }
static void ms(long n) { struct timespec t = {n / 1000, n % 1000 * 1000000}; nanosleep(&t, NULL); }
static void nothing(int sig) { (void) sig; }
static int ready(int fd, short what, int wait) { struct pollfd p = {fd, what, 0}; return poll(&p, 1, wait) > 0 ? p.revents : 0; }
static const char *name;
static void *late(void *how) { ms(100); int fd = open(name, (int) (long) how); return (void *) (long) fd; }

int main(int argc, char **argv) {
    char folder[256], other[256], buf[64];
    snprintf(folder, sizeof(folder), "%s/fifo.XXXXXX", argc > 1 ? argv[1] : "/tmp");
    if (mkdtemp(folder) == NULL || chdir(folder) != 0) { perror(folder); return 2; }
    snprintf(other, sizeof(other), "%s/other", folder);
    name = "pipe";
    struct stat st;
    check("made, and known as one", mkfifo(name, 0640) == 0 && stat(name, &st) == 0 && S_ISFIFO(st.st_mode) && (st.st_mode & 0777) == (0640 & ~umask(022)));
    check("only once", mkfifo(name, 0640) == -1 && errno == EEXIST);
    check("a writer that does not wait needs a reader", open(name, O_WRONLY | O_NONBLOCK) == -1 && errno == ENXIO);
    int r = open(name, O_RDONLY | O_NONBLOCK), w = open(name, O_WRONLY | O_NONBLOCK);
    check("a reader that does not wait", r >= 0 && w >= 0);
    check("nothing there yet", read(r, buf, 9) == -1 && errno == EAGAIN);
    check("in order", write(w, "one", 3) == 3 && write(w, "two", 3) == 3 && ready(r, POLLIN, 0) & POLLIN && read(r, buf, 64) == 6 && memcmp(buf, "onetwo", 6) == 0);
    check("no place in it", lseek(r, 0, SEEK_SET) == -1 && errno == ESPIPE);
    close(w);
    check("the writer left: the end, and a poll says so", ready(r, POLLIN, 0) & POLLHUP && read(r, buf, 9) == 0);
    w = open(name, O_WRONLY);
    check("another one came", w >= 0 && write(w, "x", 1) == 1 && read(r, buf, 9) == 1);
    signal(SIGPIPE, SIG_IGN);
    close(r);
    check("nobody reads: EPIPE", write(w, "x", 1) == -1 && errno == EPIPE);
    close(w);
    w = open(name, O_RDWR); write(w, "lost", 4); close(w);
    r = open(name, O_RDONLY | O_NONBLOCK);
    check("what nobody read is gone with the last one", read(r, buf, 9) == 0);
    close(r);

    pthread_t t; void *got;
    pthread_create(&t, NULL, late, (void *) (long) O_WRONLY);
    r = open(name, O_RDONLY); pthread_join(t, &got);
    check("a reader waits for a writer", r >= 0 && (long) got >= 0);
    close(r); close((int) (long) got);
    pthread_create(&t, NULL, late, (void *) (long) O_RDONLY);
    w = open(name, O_WRONLY); pthread_join(t, &got); r = (int) (long) got;
    check("a writer waits for a reader", w >= 0 && r >= 0);

    pid_t child = fork();
    if (child == 0) { close(r); char part[1000]; for (int i = 0; i < 300; i++) { memset(part, i, sizeof(part)); if (write(w, part, sizeof(part)) != sizeof(part)) _exit(1); } _exit(0); }
    close(w);
    long total = 0; int good = 1; unsigned char part[777]; ssize_t n;
    while ((n = read(r, part, sizeof(part))) > 0) { for (ssize_t i = 0; i < n; i++) good &= part[i] == (unsigned char) ((total + i) / 1000); total += n; }
    int status; waitpid(child, &status, 0);
    check("more than fits, from another process", total == 300000 && good && status == 0);
    close(r);

    struct sigaction action = {.sa_handler = nothing}; sigaction(SIGALRM, &action, NULL);
    struct timespec before, after; clock_gettime(CLOCK_MONOTONIC, &before); alarm(1);
    check("a signal ends the wait", open(name, O_RDONLY) == -1 && errno == EINTR);
    clock_gettime(CLOCK_MONOTONIC, &after);
    check("at once", after.tv_sec - before.tv_sec < 3);

    int path = open(name, O_PATH);
    check("O_PATH does not open the pipe", path >= 0 && fstat(path, &st) == 0 && S_ISFIFO(st.st_mode) && open(name, O_WRONLY | O_NONBLOCK) == -1);
    close(path);
    r = open(name, O_RDONLY | O_NONBLOCK);
    if (link(name, other) == 0) {
        w = open(other, O_WRONLY | O_NONBLOCK);
        check("two names of one", w >= 0 && write(w, "l", 1) == 1 && read(r, buf, 9) == 1);
        close(w); unlink(other);
    }
    check("renamed while it is open", rename(name, other) == 0 && (w = open(other, O_WRONLY | O_NONBLOCK)) >= 0 && write(w, "r", 1) == 1 && read(r, buf, 9) == 1);
    check("removed while it is open", unlink(other) == 0 && write(w, "u", 1) == 1 && read(r, buf, 9) == 1 && fstat(r, &st) == 0 && S_ISFIFO(st.st_mode));
    check("another one of that name is another one", mkfifo(other, 0600) == 0 && open(other, O_WRONLY | O_NONBLOCK) == -1 && errno == ENXIO);
    close(r); close(w); unlink(other); chdir("/"); rmdir(folder);
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
