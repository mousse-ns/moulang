/* Bench task B, equivalent C version (compile/runtime/size race
 * only; the task comparison is task.mou vs task.py). Same input,
 * same output. Run from the repo root:
 *   cc -O2 -o bench/work/logstats/task_c bench/tasks/logstats/task.c
 *   ./bench/work/logstats/task_c [n_files] [top_n]   defaults: 20 5
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define MAX_CODES 256

typedef struct { char code[64]; long count; } CodeCount;

static int cmp_rank(const void *a, const void *b) {
    const CodeCount *x = a, *y = b;
    if (x->count != y->count) return x->count < y->count ? 1 : -1;
    return strcmp(x->code, y->code);
}

int main(int argc, char **argv) {
    int n_files = argc > 1 ? atoi(argv[1]) : 20;
    int top_n = argc > 2 ? atoi(argv[2]) : 5;
    long total = 0, errors = 0;
    CodeCount counts[MAX_CODES];
    int n_codes = 0;
    char path[256], line[4096];
    for (int f = 0; f < n_files; f++) {
        snprintf(path, sizeof path,
                 "bench/work/logstats/input/log-%02d.txt", f);
        FILE *fp = fopen(path, "r");
        if (!fp) { perror(path); return 1; }
        while (fgets(line, sizeof line, fp)) {
            size_t len = strlen(line);
            while (len && (line[len - 1] == '\n' || line[len - 1] == '\r'))
                line[--len] = '\0';
            if (!len) continue;
            total++;
            if (!strstr(line, "level=ERROR")) continue;
            errors++;
            char *at = strstr(line, "code=");
            if (!at) continue;
            at += 5;
            char *stop = strchr(at, ' ');
            if (stop) *stop = '\0';
            int i;
            for (i = 0; i < n_codes; i++)
                if (!strcmp(counts[i].code, at)) break;
            if (i == n_codes && n_codes < MAX_CODES) {
                snprintf(counts[i].code, sizeof counts[i].code, "%s", at);
                counts[i].count = 0;
                n_codes++;
            }
            if (i < n_codes) counts[i].count++;
        }
        fclose(fp);
    }
    qsort(counts, (size_t)n_codes, sizeof counts[0], cmp_rank);
    char report[8192];
    int off = snprintf(report, sizeof report,
        "# Log summary\n\nfiles: %d\ntotal_lines: %ld\n"
        "error_lines: %ld\ndistinct_codes: %d\n\n"
        "## Top %d error codes\n\n",
        n_files, total, errors, n_codes, top_n);
    for (int i = 0; i < top_n && i < n_codes; i++)
        off += snprintf(report + off, sizeof report - (size_t)off,
                        "- %s: %ld\n", counts[i].code, counts[i].count);
    FILE *out = fopen("bench/work/logstats/summary.md", "w");
    if (!out) { perror("summary.md"); return 1; }
    fputs(report, out);
    fclose(out);
    fputs(report, stdout);
    return 0;
}
