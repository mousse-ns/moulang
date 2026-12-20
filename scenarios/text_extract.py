#!/usr/bin/env python3
"""Scenario: extract emails/URLs/dates/TODOs (same I/O as .mou)."""
import re
from pathlib import Path

body = Path("scenarios/fixtures/notes.txt").read_text(encoding="utf-8")
emails = sorted({e.lower().rstrip(".") for e in
                 re.findall(r"[\w.+-]+@[\w-]+\.[\w.]+", body)})
urls = sorted({u.rstrip(".") for u in
               re.findall(r"https?://[^\s)]+", body)})
dates = sorted({d for d in re.findall(r"\b\d{4}-\d{2}-\d{2}\b", body)
                if 1 <= int(d[5:7]) <= 12 and 1 <= int(d[8:10]) <= 31})
todos = sorted(f"{p} {t}" for p, t in
               re.findall(r"TODO:\s*\[(P\d)\]\s*(.*)", body))
report = "# Text extract\n\n"
for title, items in [("Emails", emails), ("URLs", urls),
                     ("Dates", dates), ("TODOs", todos)]:
    report += f"## {title} ({len(items)})\n\n"
    report += "".join(f"- {item}\n" for item in items) + "\n"
print(report, end="")
