#!/usr/bin/env python3
"""Scenario: table page snapshot -> Markdown report (same I/O as .mou)."""
import html
import re
from pathlib import Path

body = Path("scenarios/fixtures/table.html").read_text(encoding="utf-8")
rows = []
for tr in re.findall(r"<tr>(.*?)</tr>", body, re.S):
    cells = [html.unescape(re.sub(r"<[^>]+>", "", c)).strip()
             for c in re.findall(r"<td>(.*?)</td>", tr, re.S)]
    if len(cells) == 3:
        rows.append((cells[0], float(cells[1].replace(",", "")),
                     float(cells[2].replace(",", ""))))
rows.sort(key=lambda r: -r[1])
report = f"# Table report\n\nrows: {len(rows)}\n\n"
report += "| Item | Current | Previous | Change |\n|---|---|---|---|\n"
alerts = ""
for name, cur, prev in rows:
    pct = (cur - prev) / prev * 100
    report += f"| {name} | {cur:.2f} | {prev:.2f} | {pct:+.1f}% |\n"
    if abs(pct) >= 10:
        alerts += f"- {name}: {pct:+.1f}%\n"
report += "\n## Alerts (|change| >= 10%)\n\n" + (alerts or "- none\n")
Path("scenarios/work/fetch_report.md").write_text(report, encoding="utf-8")
print(report, end="")
