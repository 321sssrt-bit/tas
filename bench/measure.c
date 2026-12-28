#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <sched.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

static void usage(void) {
    fprintf(stderr,
            "usage: measure [--pin <cpu>] [--pin-list <list>] [--warmup <n>] "
            "<stdout_file> <cmd> [args...]\n"
            "  --pin <cpu>       Pin parent & child to a single CPU core (e.g. 5)\n"
            "  --pin-list <list> Pin parent & child to a CPU list/ranges (e.g. 5-9,15-19)\n"
            "  --warmup <n>      Run <n> untimed warmup executions before timing (default 0)\n");
}

static int parse_cpu_list(const char *spec, cpu_set_t *set) {
    CPU_ZERO(set);
    const char *p = spec;
    if (!p || !*p) return -1;
    while (*p) {
        char *end = NULL;
        long lo = strtol(p, &end, 10);
        if (end == p || lo < 0 || lo >= CPU_SETSIZE) return -1;
        long hi = lo;
        if (*end == '-') {
            p = end + 1;
            hi = strtol(p, &end, 10);
            if (end == p || hi < lo || hi >= CPU_SETSIZE) return -1;
        }
        for (long c = lo; c <= hi; c++) {
            CPU_SET((int)c, set);
        }
        if (*end == ',') {
            p = end + 1;
            if (!*p) return -1;
        } else if (*end == '\0') {
            break;
        } else {
            return -1;
        }
    }
    return CPU_COUNT(set) > 0 ? 0 : -1;
}

static int run_once(const char *out_path, char **child_argv,
                    double *out_ms, long *out_rss, int *out_rc) {
    int fd = open(out_path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0) {
        perror("open");
        return -1;
    }

    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);

    pid_t pid = vfork();
    if (pid == 0) {
        dup2(fd, STDOUT_FILENO);
        close(fd);
        execvp(child_argv[0], child_argv);
        _exit(127);
    }
    if (pid < 0) {
        perror("vfork");
        close(fd);
        return -1;
    }
    close(fd);

    int status = 0;
    struct rusage ru;
    memset(&ru, 0, sizeof(ru));
    while (wait4(pid, &status, 0, &ru) < 0) {
        if (errno != EINTR) {
            perror("wait4");
            return -1;
        }
    }
    clock_gettime(CLOCK_MONOTONIC, &t1);

    if (out_ms) {
        *out_ms = (double)(t1.tv_sec - t0.tv_sec) * 1000.0 +
                  (double)(t1.tv_nsec - t0.tv_nsec) / 1e6;
    }
    if (out_rss) {
        *out_rss = ru.ru_maxrss;
    }
    if (out_rc) {
        *out_rc = WIFEXITED(status) ? WEXITSTATUS(status) : 128 + WTERMSIG(status);
    }
    return 0;
}

int main(int argc, char **argv) {
    int use_pin = 0;
    cpu_set_t mask;
    CPU_ZERO(&mask);
    int warmup = 0;

    int argi = 1;
    while (argi < argc) {
        if (strcmp(argv[argi], "--pin") == 0) {
            if (argi + 1 >= argc) { usage(); return 2; }
            if (parse_cpu_list(argv[argi + 1], &mask) != 0) {
                fprintf(stderr, "invalid --pin value: %s\n", argv[argi + 1]);
                return 2;
            }
            use_pin = 1;
            argi += 2;
        } else if (strcmp(argv[argi], "--pin-list") == 0) {
            if (argi + 1 >= argc) { usage(); return 2; }
            if (parse_cpu_list(argv[argi + 1], &mask) != 0) {
                fprintf(stderr, "invalid --pin-list value: %s\n", argv[argi + 1]);
                return 2;
            }
            use_pin = 1;
            argi += 2;
        } else if (strcmp(argv[argi], "--warmup") == 0) {
            if (argi + 1 >= argc) { usage(); return 2; }
            char *end = NULL;
            long w = strtol(argv[argi + 1], &end, 10);
            if (end == argv[argi + 1] || *end != '\0' || w < 0 || w > 10000) {
                fprintf(stderr, "invalid --warmup value: %s\n", argv[argi + 1]);
                return 2;
            }
            warmup = (int)w;
            argi += 2;
        } else if (strcmp(argv[argi], "--") == 0) {
            argi++;
            break;
        } else {
            break;
        }
    }

    if (argc - argi < 2) {
        usage();
        return 2;
    }

    const char *out_path = argv[argi];
    char **child_argv = &argv[argi + 1];

    if (use_pin) {
        if (sched_setaffinity(0, sizeof(mask), &mask) != 0) {
            perror("sched_setaffinity");
            return 2;
        }
    }

    for (int i = 0; i < warmup; i++) {
        int wrc = 0;
        if (run_once(out_path, child_argv, NULL, NULL, &wrc) != 0) return 2;
        if (wrc != 0) {
            fprintf(stderr, "warmup run %d failed with exit code %d\n", i + 1, wrc);
            return 2;
        }
    }

    double ms = 0.0;
    long rss = 0;
    int rc = 0;
    if (run_once(out_path, child_argv, &ms, &rss, &rc) != 0) return 2;

    printf("%.6f %ld %d\n", ms, rss, rc);
    return 0;
}
