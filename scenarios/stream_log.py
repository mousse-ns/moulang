#!/usr/bin/env python3
"""Scenario: streamed log batch (same I/O as stream_log.mou)."""
import os
import re
import tempfile
from collections import Counter
from pathlib import Path

LINE = re.compile(r"^(\d{4}-\d{2}-\d{2})T(\d{2}):\d{2}:\d{2} "
                  r"(INFO|WARN|ERROR) (\S+) (.*)$")
total = malformed = continuation = files = 0
levels, services, hours, errors = Counter(), Counter(), Counter(), Counter()
for path in sorted(Path("scenarios/fixtures/logs").glob("*.log")):
    files += 1
    with path.open(encoding="utf-8") as fh:
        for raw in fh:
            raw = raw.rstrip("\n")
            if raw.startswith(" "):
                continuation += 1
                continue
            if not raw.strip():
                continue
            total += 1
            m = LINE.match(raw.strip())
            if not m:
                malformed += 1
                continue
            _, hour, level, service, msg = m.groups()
            levels[level] += 1
            services[service] += 1
            hours[hour] += 1
            if level == "ERROR":
                errors[re.sub(r"\d+", "#", msg)] += 1
parsed = total - malformed
report = "# Log batch report\n\n"
report += f"files: {files}\nlines: {total}\nmalformed: {malformed}\n"
report += f"continuation: {continuation}\n"
report += f"error_rate: {levels['ERROR'] / parsed * 100:.1f}%\n\n"
for title, counter in [("By level", levels), ("By service", services),
                       ("By hour", hours),
                       ("Top error signatures", errors)]:
    report += f"## {title}\n\n"
    for key, n in sorted(counter.items(), key=lambda kv: (-kv[1], kv[0])):
        report += f"- {key}: {n}\n"
    report += "\n"
fd, tmp = tempfile.mkstemp(dir="scenarios/work", prefix=".stream_log.")
with os.fdopen(fd, "w", encoding="utf-8") as fh:
    fh.write(report)
os.replace(tmp, "scenarios/work/stream_log.md")
print(report, end="")
