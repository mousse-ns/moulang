#!/usr/bin/env python3
"""Bench task A (scenario: fetch a price table, write a report).

Same input, same output as task.mou. Run from the repo root:
  python3 bench/tasks/fetch_report/task.py offline
  python3 bench/tasks/fetch_report/task.py local 18765
Input is a synthetic fixture; no real site is involved.
Writes bench/work/fetch_report/report.md and prints it to stdout.
Idiomatic Python: re for cell extraction, Decimal-free integer cents
via string split (same rounding rule as the Moulang side).
"""
import re
import sys
import urllib.request
from pathlib import Path

CELL = re.compile(r'lcd-num-l">([0-9.]+)</td>')


def parse_cents(text):
    if "." not in text:
        return int(text) * 100
    whole, frac = text.split(".", 1)
    cents = int(whole) * 100
    if frac:
        cents += int((frac + "00")[:2])
        if len(frac) > 2 and frac[2] >= "5":
            cents += 1
    return cents


def cells_after(body, label, count):
    at = body.find(label)
    if at < 0:
        raise ValueError(f"row not found in page: {label}")
    found = CELL.findall(body, at)
    if len(found) < count:
        raise ValueError("price cell not found in page")
    return [parse_cents(c) for c in found[:count]]


def format_cents(cents):
    return f"{cents // 100}.{cents % 100:02d}"


def row_line(label, high, low, avg):
    return (f"| {label} | {format_cents(high)} | {format_cents(low)}"
            f" | {format_cents(avg)} |\n")


def fetch_page(url):
    with urllib.request.urlopen(url, timeout=10) as resp:
        if resp.status != 200:
            raise ValueError(f"fetch returned HTTP {resp.status}")
        return resp.read().decode("utf-8", "replace")


def build_report(body, mode):
    rows = []
    for label in ("Widget Large", "Widget Medium", "Widget Small"):
        high, low, avg = cells_after(body, label, 3)
        rows.append(row_line(label, high, low, avg))
    series = [cells_after(body, label, 5)[4]
              for label in ("Series X", "Series Y", "Series Z")]
    report = "# 价格表报告\n\n"
    report += ("来源：合成 fixture 页面"
               f"（{mode}）\n\n")
    report += "## 合约价（USD）\n\n"
    report += "| 规格 | High | Low | Average |\n|---|---|---|---|\n"
    report += "".join(rows)
    report += "\n## 现货均价（USD）\n\n"
    for label, cents in zip(("Series X", "Series Y", "Series Z"), series):
        report += f"- {label}: {format_cents(cents)}\n"
    return report


def main(argv):
    # BENCH_DIAG_POINT
    mode = "offline snapshot bench/tasks/fetch_report/input.html"
    if argv and argv[0] == "local":
        port = argv[1] if len(argv) > 1 else "18765"
        url = "http://127.0.0.1:" + port + "/input.html"
        body = fetch_page(url)
        mode = "local fetch " + url
    else:
        body = Path("bench/tasks/fetch_report/input.html").read_text(encoding="utf-8")
    report = build_report(body, mode)
    out = Path("bench/work/fetch_report/report.md")
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(report, encoding="utf-8")
    sys.stdout.write(report)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
