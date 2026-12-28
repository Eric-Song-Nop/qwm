/*
 * tests/e2e/apps/stateful_snap_app.c — Offline stateful test app for Capability 6
 * (CRIU hibernate, incremental pre-dump, interactive restore, isolated speculative branch).
 *
 * Holds in-memory state (counter + 4 MiB working set for realistic dirty-page delta)
 * and responds to SIGUSR1 (increment counter & write state file) and SIGUSR2 (dirty 256 KiB).
 * Uses only closed std fds when --daemonize is passed so CRIU dumps cleanly without tty fds!
 */
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static volatile sig_atomic_t g_inc = 0;
static volatile sig_atomic_t g_dirty = 0;
static volatile sig_atomic_t g_stop = 0;

static void on_usr1(int s) { (void)s; g_inc = 1; }
static void on_usr2(int s) { (void)s; g_dirty = 1; }
static void on_term(int s) { (void)s; g_stop = 1; }

int main(int argc, char **argv) {
    const char *state_file = "/tmp/snap_state.txt";
    size_t mem_mb = 4u;
    int detach_stdio = 0;

    for (int i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--state-file") == 0 && i + 1 < argc) state_file = argv[++i];
        else if (strcmp(argv[i], "--mem-mb") == 0 && i + 1 < argc) mem_mb = (size_t)strtoul(argv[++i], NULL, 10);
        else if (strcmp(argv[i], "--detach-stdio") == 0) detach_stdio = 1;
    }

    if (detach_stdio) {
        setsid();
        int devnull = open("/dev/null", O_RDWR);
        if (devnull >= 0) {
            dup2(devnull, 0);
            dup2(devnull, 1);
            dup2(devnull, 2);
            if (devnull > 2) close(devnull);
        }
    }

    signal(SIGUSR1, on_usr1);
    signal(SIGUSR2, on_usr2);
    signal(SIGTERM, on_term);

    size_t bytes = mem_mb * 1024u * 1024u;
    uint8_t *arena = calloc(1u, bytes);
    if (!arena) return 1;
    /* Touch all pages so base working set is resident */
    for (size_t i = 0u; i < bytes; i += 4096u) {
        arena[i] = (uint8_t)((i >> 12) & 0xFFu);
    }

    uint64_t counter = 42u;
    uint64_t epoch = 1u;

    /* Write initial state */
    FILE *fp = fopen(state_file, "w");
    if (fp) {
        fprintf(fp, "pid=%d counter=%llu epoch=%llu checksum=%u\n",
                (int)getpid(), (unsigned long long)counter, (unsigned long long)epoch, (unsigned)arena[0]);
        fclose(fp);
    }

    while (!g_stop) {
        pause();
        if (g_dirty) {
            g_dirty = 0;
            epoch += 1u;
            /* Dirty 256 KiB (64 pages) for incremental delta measurement */
            size_t dsz = (bytes >= 262144u) ? 262144u : bytes;
            for (size_t i = 0u; i < dsz; i += 4096u) {
                arena[i] = (uint8_t)(arena[i] + 1u);
            }
        }
        if (g_inc) {
            g_inc = 0;
            counter += 1u;
            fp = fopen(state_file, "w");
            if (fp) {
                fprintf(fp, "pid=%d counter=%llu epoch=%llu checksum=%u\n",
                        (int)getpid(), (unsigned long long)counter, (unsigned long long)epoch, (unsigned)arena[0]);
                fclose(fp);
            }
        }
    }

    free(arena);
    return 0;
}
