/* Bench measurement helper: fork/exec one command, report wall
 * time, child peak RSS (wait4 ru_maxrss) and exit code.
 * Why not measure from Python: a forked child's ru_maxrss carries
 * the parent's high-water mark, so every small program measured
 * from the Python runner floors at the runner's own ~17 MiB.
 * This helper is ~1 MiB, so the floor is negligible. There is no
 * /usr/bin/time in this environment; this is the equivalent.
 * Usage: measure OUTFILE ERRFILE -- CMD [ARGS...]
 * Prints: wall_seconds peak_rss_kb exit_code
 */
#define _DEFAULT_SOURCE
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>

int main(int argc, char **argv) {
    if (argc < 5 || strcmp(argv[3], "--")) {
        fprintf(stderr, "usage: measure OUTFILE ERRFILE -- CMD...\n");
        return 2;
    }
    int out_fd = open(argv[1], O_WRONLY | O_CREAT | O_TRUNC, 0644);
    int err_fd = open(argv[2], O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (out_fd < 0 || err_fd < 0) { perror("open"); return 2; }
    struct timespec t0, t1;
    clock_gettime(CLOCK_MONOTONIC, &t0);
    pid_t pid = fork();
    if (pid == 0) {
        dup2(out_fd, 1);
        dup2(err_fd, 2);
        execvp(argv[4], &argv[4]);
        _exit(127);
    }
    int status;
    struct rusage ru;
    wait4(pid, &status, 0, &ru);
    clock_gettime(CLOCK_MONOTONIC, &t1);
    double wall = (double)(t1.tv_sec - t0.tv_sec)
        + (double)(t1.tv_nsec - t0.tv_nsec) / 1e9;
    int code = WIFEXITED(status) ? WEXITSTATUS(status)
        : 128 + WTERMSIG(status);
    printf("%.6f %ld %d\n", wall, ru.ru_maxrss, code);
    return 0;
}
