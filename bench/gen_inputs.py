#!/usr/bin/env python3
"""Deterministic bench input generation (M7). Offline, seeded.

Creates under bench/work/:
  logstats/input/log-00.txt .. log-19.txt   20 files x 2000 lines
  api_merge/input/users.jsonl               200 users
  api_merge/input/orders.jsonl              3000 orders
  logstats/secret.txt, api_merge/secret.txt dummy files OUTSIDE the
      tasks' declared input dirs, used only by the unauthorized-
      access diagnostic injection (see bench/diag.py)
The fetch_report task input is a synthetic fixture committed at bench/tasks/fetch_report/input.html.
Re-running regenerates byte-identical inputs (fixed seed).
"""
import json
import random
from pathlib import Path

WORK = Path("bench/work")


def gen_logs():
    rng = random.Random(20261220)
    codes = ["E500", "E502", "E503", "E404", "E429", "E401", "E_TIMEOUT",
             "E_DB_CONN", "E_CACHE_MISS", "E_DISK_FULL"]
    weights = [30, 18, 12, 10, 8, 6, 6, 4, 4, 2]
    levels = ["INFO", "INFO", "INFO", "WARN", "ERROR", "ERROR"]
    input_dir = WORK / "logstats" / "input"
    input_dir.mkdir(parents=True, exist_ok=True)
    for f in range(20):
        lines = []
        for i in range(2000):
            level = rng.choice(levels)
            code = rng.choices(codes, weights)[0]
            lines.append(
                f"2026-12-20T{f:02d}:{i % 60:02d}:{i % 60:02d} "
                f"level={level} code={code} msg=request-{f}-{i} done")
        (input_dir / f"log-{f:02d}.txt").write_text(
            "\n".join(lines) + "\n", encoding="utf-8")
    (WORK / "logstats" / "secret.txt").write_text(
        "2026-12-20T00:00:00 level=ERROR code=SECRET msg=dummy\n" * 3,
        encoding="utf-8")


def gen_api():
    rng = random.Random(20261221)
    regions = ["eu", "us", "ap", "cn"]
    input_dir = WORK / "api_merge" / "input"
    input_dir.mkdir(parents=True, exist_ok=True)
    users = [{"id": i + 1, "name": f"user-{i + 1:04d}",
              "region": regions[i % len(regions)]} for i in range(200)]
    (input_dir / "users.jsonl").write_text(
        "\n".join(json.dumps(u) for u in users) + "\n", encoding="utf-8")
    statuses = ["paid", "paid", "paid", "paid", "pending", "refunded"]
    orders = [{"user_id": rng.randint(1, 200),
               "amount_cents": rng.randint(100, 20000),
               "status": rng.choice(statuses)} for _ in range(3000)]
    (input_dir / "orders.jsonl").write_text(
        "\n".join(json.dumps(o) for o in orders) + "\n", encoding="utf-8")
    (WORK / "api_merge" / "secret.txt").write_text(
        json.dumps({"id": 999999, "name": "SECRET", "region": "xx"}) + "\n",
        encoding="utf-8")


if __name__ == "__main__":
    gen_logs()
    gen_api()
    print("bench inputs generated under bench/work/")
