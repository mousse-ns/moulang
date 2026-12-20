#!/usr/bin/env python3
"""Scenario: orchestrate external tools (same I/O as .mou)."""
import subprocess
from pathlib import Path

report = "# Proc report\n\n"
total_lines = total_todos = 0
for path in sorted(Path("scenarios/fixtures/proc").iterdir()):
    wc = subprocess.run(["wc", "-l", str(path)], capture_output=True,
                        text=True, check=True)
    lines = int(wc.stdout.split()[0])
    grep = subprocess.run(["grep", "-c", "TODO", str(path)],
                          capture_output=True, text=True)
    todos = int(grep.stdout.strip()) if grep.returncode == 0 else 0
    sha = subprocess.run(["sha256sum", str(path)], capture_output=True,
                         text=True, check=True)
    digest = sha.stdout.split()[0][:12]
    report += (f"- {path.name}: lines={lines} todos={todos} "
               f"sha256={digest}\n")
    total_lines += lines
    total_todos += todos
report += f"\ntotal_lines: {total_lines}\ntotal_todos: {total_todos}\n"
print(report, end="")
