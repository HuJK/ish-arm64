// Calls that wait while a signal comes every millisecond whose handler has SA_RESTART: open() of a named pipe, flock(), and
// fcntl(F_SETLKW) are begun again, as on Linux, and never give EINTR. Without SA_RESTART they do.
// Passes on hardware; prints "N passed, M failed".
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

static int passed, failed;
static void check(const char *what, int ok) { printf("%-52s %s (%s)\n", what, ok ? "ok" : "FAIL", ok ? "" : strerror(errno)); fflush(stdout); ok ? passed++ : failed++; }
static volatile int count;
static void on(int sig) { (void) sig; count++; }
static void every_ms(int flags) {
    struct sigaction a = {.sa_handler = on, .sa_flags = flags}; sigaction(SIGALRM, &a, NULL);
    struct itimerval t = {{0, flags < 0 ? 0 : 1000}, {0, 1000}}; setitimer(ITIMER_REAL, &t, NULL);
}
static void quiet(void) { struct itimerval t = {0}; setitimer(ITIMER_REAL, &t, NULL); }
static void nap(int ms) { struct timespec t = {0, ms * 1000000L}; while (nanosleep(&t, &t) != 0 && errno == EINTR); }

int main(void) {
    char pipe_name[] = "/tmp/restart.pXXXXXX", lock_name[] = "/tmp/restart.lXXXXXX";
    close(mkstemp(pipe_name)); unlink(pipe_name); mkfifo(pipe_name, 0600);
    int fd = mkstemp(lock_name);
    for (int way = 0; way < 2; way++) {
        pid_t other = fork();
        if (other == 0) { nap(150); close(open(pipe_name, way ? O_RDONLY : O_WRONLY)); _exit(0); }
        count = 0; every_ms(SA_RESTART);
        int got = open(pipe_name, way ? O_WRONLY : O_RDONLY), err = errno; quiet(); errno = err;
        check(way ? "open a pipe to write" : "open a pipe to read", got >= 0 && count > 0);
        close(got); while (waitpid(other, NULL, 0) < 0 && errno == EINTR);
    }
    int ready[2]; pipe(ready);
    pid_t other = fork();
    if (other == 0) {
        int own = open(lock_name, O_RDWR); flock(own, LOCK_EX);
        struct flock l = {.l_type = F_WRLCK, .l_whence = SEEK_SET}; fcntl(own, F_SETLK, &l);
        write(ready[1], "", 1); nap(200); _exit(0);
    }
    char byte; read(ready[0], &byte, 1);
    count = 0; every_ms(SA_RESTART);
    int r = flock(fd, LOCK_EX), err = errno; quiet(); errno = err;
    check("flock", r == 0 && count > 0); if (getenv("SAY")) printf("   r %d, errno %d, %d signals\n", r, err, count);
    while (waitpid(other, NULL, 0) < 0 && errno == EINTR);
    other = fork();
    if (other == 0) {
        int own = open(lock_name, O_RDWR); struct flock l = {.l_type = F_WRLCK, .l_whence = SEEK_SET}; fcntl(own, F_SETLK, &l);
        write(ready[1], "", 1); nap(200); _exit(0);
    }
    read(ready[0], &byte, 1);
    count = 0; every_ms(SA_RESTART);
    struct flock l = {.l_type = F_WRLCK, .l_whence = SEEK_SET};
    r = fcntl(fd, F_SETLKW, &l); err = errno; quiet(); errno = err;
    check("fcntl(F_SETLKW)", r == 0 && count > 0); if (getenv("SAY")) printf("   r %d, errno %d, %d signals\n", r, err, count);
    while (waitpid(other, NULL, 0) < 0 && errno == EINTR);
    every_ms(0); errno = 0;
    r = open(pipe_name, O_RDONLY); err = errno; quiet();
    check("without SA_RESTART: EINTR", r < 0 && err == EINTR);
    unlink(pipe_name); unlink(lock_name);
    printf("%d passed, %d failed\n", passed, failed);
    return failed != 0;
}
