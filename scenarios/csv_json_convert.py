#!/usr/bin/env python3
"""Scenario: CSV -> JSON Lines + stats (same I/O as .mou)."""
import csv
import json
from pathlib import Path

with open("scenarios/fixtures/data.csv", newline="",
          encoding="utf-8") as fh:
    rows = list(csv.DictReader(fh))
out = ""
amounts = []
for row in rows:
    record = {}
    for key, value in row.items():
        if key == "amount":
            record[key] = float(value) if value else None
            if value:
                amounts.append(float(value))
        else:
            record[key] = value
    out += json.dumps(record) + "\n"
out += (f"# rows={len(rows)} amount_sum={sum(amounts):.2f} "
        f"amount_avg={sum(amounts) / len(amounts):.2f} "
        f"amount_min={min(amounts):.2f} amount_max={max(amounts):.2f}\n")
Path("scenarios/work/data.jsonl").write_text(out, encoding="utf-8")
print(out, end="")
