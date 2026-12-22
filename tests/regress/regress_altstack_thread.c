// The alternate signal stack belongs to a thread, not to the process: threads that share signal
// handlers (CLONE_SIGHAND) still run them on stacks of their own. iSH kept it with the handlers,
// so the last thread to call sigaltstack decided for all of them. A Go program then found itself
// in a handler on a stack it did not know and spun in runtime.needm forever, now and then.
//
//   aarch64-linux-musl-gcc -static -O1 -pthread -o altstack regress_altstack_thread.c
//
// Prints one line per check; exit status 0 when all pass. The output matches a real Linux.
#define _GNU_SOURCE
#include <pthread.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/wait.h>
#include <unistd.h>

#define SIZE 65536
#define THREADS 4
static char stacks[THREADS + 1][SIZE] __attribute__((aligned(16)));
static __thread void *volatile handler_sp;
static pthread_barrier_t barrier;
static int failed;

static void check(const char *name, int ok) {
    printf("%s: %s\n", name, ok ? "ok" : "FAILED");
    if (!ok) failed = 1;
}
static void handler(int sig) { (void) sig; char here; handler_sp = &here; }
static int within(void *p, int i) { return (char *) p >= stacks[i] && (char *) p < stacks[i] + SIZE; }
static int current_is(int i) {
    stack_t now;
    sigaltstack(NULL, &now);
    return i < 0 ? (now.ss_flags & SS_DISABLE) != 0 : now.ss_sp == stacks[i] && !(now.ss_flags & SS_DISABLE);
}
static void set(int i) { stack_t ss = {.ss_sp = stacks[i], .ss_size = SIZE}; sigaltstack(&ss, NULL); }

static void *thread(void *arg) {
    long i = (long) arg, ok = current_is(-1); // a new thread has none, whatever its creator has
    set(i);
    pthread_barrier_wait(&barrier);           // every thread has set its own
    ok = ok && current_is(i);
    pthread_kill(pthread_self(), SIGUSR2);
    ok = ok && within(handler_sp, i);
    pthread_barrier_wait(&barrier);
    return (void *) ok;
}

int main(void) {
    struct sigaction action = {.sa_handler = handler, .sa_flags = SA_ONSTACK};
    sigaction(SIGUSR2, &action, NULL);
    set(0);
    pthread_t threads[THREADS];
    pthread_barrier_init(&barrier, NULL, THREADS + 1);
    for (long i = 0; i < THREADS; i++) pthread_create(&threads[i], NULL, thread, (void *) (i + 1));
    pthread_barrier_wait(&barrier);
    check("the main thread keeps its stack", current_is(0));
    raise(SIGUSR2);
    check("its handler runs on it", within(handler_sp, 0));
    pthread_barrier_wait(&barrier);
    int all = 1;
    for (int i = 0; i < THREADS; i++) { void *ok; pthread_join(threads[i], &ok); all = all && ok != NULL; }
    check("each thread has its own", all);
    fflush(stdout);
    pid_t child = fork();
    if (child == 0) _exit(current_is(0) ? 0 : 1);
    int status = 1;
    waitpid(child, &status, 0);
    check("a forked child keeps the stack", status == 0);
    return failed;
}
