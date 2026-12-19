/* Bench kernel: integer hash loop, identical algorithm in
 * kernel.mou and kernel.py. Usage: kernel [n]  (default 2000000)
 * x = (x * 1103515245 + 12345) % 2147483647, x0 = 42; prints x.
 * Compiled with cc -O2 (same flags as the Makefile CFLAGS). */
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv) {
    int64_t n = argc > 1 ? strtoll(argv[1], NULL, 10) : 2000000;
    int64_t x = 42;
    for (int64_t i = 0; i < n; i++) {
        x = (x * 1103515245 + 12345) % 2147483647;
    }
    printf("%lld\n", (long long)x);
    return 0;
}
