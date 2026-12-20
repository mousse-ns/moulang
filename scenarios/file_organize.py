#!/usr/bin/env python3
"""Scenario: organize an inbox directory (same report as .mou).

Python renames (moves) the files; the Moulang version can only copy.
"""
import shutil
from pathlib import Path

CATEGORIES = {"pdf": "docs", "txt": "docs", "md": "docs",
              "jpg": "images", "png": "images", "gif": "images",
              "csv": "data", "json": "data",
              "gz": "archives", "zip": "archives", "tar": "archives"}
inbox = Path("scenarios/work/inbox_py")
seen = {}
report = "# Organize report\n\n"
moved = 0
for path in sorted(inbox.iterdir()):
    if not path.is_file():
        continue
    ext = path.suffix[1:].lower() if path.suffix else ""
    stem = path.name[:len(path.name) - len(path.suffix)] \
        if path.suffix else path.name
    cat = CATEGORIES.get(ext, "other")
    target = stem.lower().replace(" ", "_") + (f".{ext}" if ext else "")
    key = f"{cat}/{target}"
    seen[key] = seen.get(key, 0) + 1
    if seen[key] > 1:
        base = stem.lower().replace(" ", "_")
        target = f"{base}-{seen[key]}" + (f".{ext}" if ext else "")
    dest_dir = Path("scenarios/work/organized_py") / cat
    dest_dir.mkdir(parents=True, exist_ok=True)
    shutil.move(str(path), str(dest_dir / target))
    report += f"- {path.name} -> {cat}/{target}\n"
    moved += 1
report += f"\nfiles: {moved}\n"
print(report, end="")
