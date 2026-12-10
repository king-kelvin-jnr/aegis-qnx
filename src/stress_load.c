/*
 * AEGIS-QNX: Deterministic CPU & Memory Contention Generator
 * Spawns SCHED_OTHER background load workers to prove QNX 8.0 microkernel
 * priority preemption keeps the 1 kHz /dev/aegis_actuator thread deterministic.
 */

#include <pthread.h>
#include <sched.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static volatile sig_atomic_t g_keep_running = 1;

static void sig_handler(int sig) {
    (void)sig;
    g_keep_running = 0;
}

static void *burn_worker(void *arg) {
    uintptr_t id = (uintptr_t)arg;

    struct sched_param sp;
    memset(&sp, 0, sizeof(sp));
    sp.sched_priority = 10; /* Low/normal user priority */
    pthread_setschedparam(pthread_self(), SCHED_OTHER, &sp);

    const size_t buf_len = 256 * 1024;
    uint64_t *scratch = (uint64_t *)malloc(buf_len * sizeof(uint64_t));
    if (!scratch) {
        return NULL;
    }

    uint64_t state = 0x9E3779B97F4A7C15ULL ^ (uint64_t)id;
    size_t idx = 0;

    while (g_keep_running) {
        /* Mix ALU, branch, and L2 cache pressure */
        for (int i = 0; i < 4096; i++) {
            state ^= state << 13;
            state ^= state >> 7;
            state ^= state << 17;
            scratch[idx] = state;
            idx = (idx + 64) & (buf_len - 1);
        }
    }

    free(scratch);
    return NULL;
}

int main(int argc, char **argv) {
    int threads = 4;
    int duration_sec = 8;

    if (argc > 1) {
        threads = atoi(argv[1]);
        if (threads < 1) threads = 1;
        if (threads > 32) threads = 32;
    }
    if (argc > 2) {
        duration_sec = atoi(argv[2]);
        if (duration_sec < 1) duration_sec = 1;
    }

    signal(SIGINT, sig_handler);
    signal(SIGTERM, sig_handler);

    printf("[AEGIS-STRESS] Launching %d SCHED_OTHER contention threads for %ds...\n",
           threads, duration_sec);
    fflush(stdout);

    pthread_t tids[32];
    for (int i = 0; i < threads; i++) {
        pthread_create(&tids[i], NULL, burn_worker, (void *)(uintptr_t)i);
    }

    sleep((unsigned int)duration_sec);
    g_keep_running = 0;

    for (int i = 0; i < threads; i++) {
        pthread_join(tids[i], NULL);
    }

    printf("[AEGIS-STRESS] Contention test complete.\n");
    return 0;
}