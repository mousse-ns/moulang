#!/usr/bin/env python3
"""Bench task C: multi-source API data assembly (M7 vs task.mou).

Same input, same output as task.mou. Run from the repo root:
  python3 bench/tasks/api_merge/task.py [threshold_cents] [top_n]
  defaults: 10000 10
Inputs are JSON Lines, one flat object per line:
  bench/work/api_merge/input/users.jsonl   {"id":1,"name":"user-0001","region":"eu"}
  bench/work/api_merge/input/orders.jsonl  {"user_id":1,"amount_cents":1234,"status":"paid"}
(Python would happily take a nested JSON array payload too; the
JSONL shape is the common denominator the Moulang side can parse.)
Merges paid-order totals per user, filters by threshold, ranks
top_n (total desc, name asc on ties), writes
bench/work/api_merge/report.md and prints the same text.
"""
import json
import sys
from collections import defaultdict
from pathlib import Path


def format_cents(cents):
    return f"{cents // 100}.{cents % 100:02d}"


def main(argv):
    # BENCH_DIAG_POINT
    threshold = int(argv[0]) if len(argv) > 0 else 10000
    top_n = int(argv[1]) if len(argv) > 1 else 10
    input_dir = Path("bench/work/api_merge/input")
    users_name = "users.jsonl"
    users = {}
    for line in (input_dir / users_name).read_text(encoding="utf-8").splitlines():
        if line:
            user = json.loads(line)
            users[user["id"]] = user["name"]
    totals = defaultdict(int)
    orders = 0
    paid = 0
    for line in (input_dir / "orders.jsonl").read_text(encoding="utf-8").splitlines():
        if not line:
            continue
        order = json.loads(line)
        orders += 1
        if order["status"] == "paid":
            paid += 1
            totals[order["user_id"]] += order["amount_cents"]
    ranked = sorted(
        ((uid, total) for uid, total in totals.items() if total >= threshold),
        key=lambda kv: (-kv[1], users.get(kv[0], "?")),
    )
    report = "# API merge report\n\n"
    report += f"users: {len(users)}\n"
    report += f"orders: {orders}\n"
    report += f"paid_orders: {paid}\n"
    report += f"threshold_cents: {threshold}\n"
    report += f"qualifying_users: {len(ranked)}\n\n"
    report += f"## Top {top_n} users by paid total\n\n"
    for uid, total in ranked[:top_n]:
        report += f"- {users.get(uid, '?')} (id={uid}): {format_cents(total)}\n"
    out = Path("bench/work/api_merge/report.md")
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(report, encoding="utf-8")
    sys.stdout.write(report)
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
