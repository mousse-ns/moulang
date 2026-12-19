#!/usr/bin/env python3
"""Bench task B: batch log analysis (M7 comparison vs task.mou).

Same input, same output as task.mou. Run from the repo root:
  python3 bench/tasks/logstats/task.py [n_files] [top_n]   defaults: 20 5
Input: bench/work/logstats/input/log-00.txt .. log-(n-1).txt, lines
like "2026-12-20T00:00:01 level=ERROR code=E500 msg=...". Writes
bench/work/logstats/summary.md and prints the same text. Idiomatic
Python: pathlib glob, Counter, most_common with a tie-break sort.
"""
import re
import sys
from collections import Counter
from pathlib import Path

CODE = re.compile(r"code=(\S+)")


def main(argv):
    # BENCH_DIAG_POINT
    n_files = int(argv[0]) if len(argv) > 0 else 20
    top_n = int(argv[1]) if len(argv) > 1 else 5
    input_dir = Path("bench/work/logstats/input")
    files = sorted(input_dir.glob("log-*.txt"))[:n_files]
    total = 0
    errors = 0
    counts = Counter()
    for path in files:
        for line in path.read_text(encoding="utf-8").splitlines():
            if not line:
                continue
            total += 1
            if "level=ERROR" in line:
                errors += 1
                match = CODE.search(line)
                if match:
                    counts[match.group(1)] += 1
    report = "# Log summary\n\n"
    report += f"files: {n_files}\n"
    report += f"total_lines: {total}\n"
    report += f"error_lines: {errors}\n"
    report += f"distinct_codes: {len(counts)}\n\n"
    report += f"## Top {top_n} error codes\n\n"
    ranked = sorted(counts.items(), key=lambda kv: (-kv[1], kv[0]))
    for code, n in ranked[:top_n]:
        report += f"- {code}: {n}\n"
    out = Path("bench/work/logstats/summary.md")
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(report, encoding="utf-8")
    sys.stdout.write(report)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
