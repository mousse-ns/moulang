#!/usr/bin/env python3
"""Scenario: scheduled check + diff alert (same report/exit as .mou).

Python appends to its history log; the Moulang version cannot.
"""
import json
import sys
import time
from pathlib import Path

old = json.loads(Path("scenarios/fixtures/watch/old.json")
                 .read_text(encoding="utf-8"))
new_body = Path("scenarios/fixtures/watch/new.json").read_text(
    encoding="utf-8")
new = json.loads(new_body)
report = "# Watch diff\n\n"
alerts = 0
for key in sorted(old.keys() | new.keys()):
    if key not in new:
        report += f"- removed {key}: {old[key]}\n"
        alerts += 1
    elif key not in old:
        report += f"- added {key}: {new[key]}\n"
    elif old[key] != new[key]:
        pct = (new[key] - old[key]) / old[key] * 100
        mark = " ALERT" if abs(pct) >= 10 else ""
        alerts += 1 if mark else 0
        report += (f"- changed {key}: {old[key]} -> {new[key]} "
                   f"({pct:+.1f}%){mark}\n")
report += f"\nalerts: {alerts}\n"
Path("scenarios/work/watch_state.json").write_text(new_body,
                                                   encoding="utf-8")
with open("scenarios/work/watch_history_py.log", "a",
          encoding="utf-8") as fh:
    fh.write(f"checked_at_epoch={int(time.time())} alerts={alerts}\n")
print(report, end="")
sys.exit(2 if alerts else 0)
