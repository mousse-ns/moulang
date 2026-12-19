#!/usr/bin/env python3
"""Bench kernel: integer hash loop, identical algorithm in
kernel.mou and kernel.c. Usage: kernel.py [n]  (default 2000000)
x = (x * 1103515245 + 12345) % 2147483647, x0 = 42; prints x.
"""
import sys


def main(argv):
    n = int(argv[0]) if argv else 2000000
    x = 42
    for _ in range(n):
        x = (x * 1103515245 + 12345) % 2147483647
    print(x)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
