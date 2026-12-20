#!/usr/bin/env python3
"""Diagnostic-injection and modification-surface probes (M8).

For each bench task, inject the same category of fault into the
Moulang and Python versions and record exit code + stderr verbatim:
  unauthorized  host/path outside the declared scope
  type          a type error at the BENCH_DIAG_POINT marker
  budget        shrink the declared budget (Moulang); Python has no
                equivalent knob, so the Python side runs unchanged
                and the record shows it completing unprotected
Plus two compile-time-only Moulang interceptions (effect not
declared, undeclared capability) with no Python counterpart, a
modification-surface probe (one small feature change per task,
diff line counts, outputs re-verified equal), and two attribution
probes (same program with the cpu_ms budget field removed).
Called by bench/run_bench.py; not meant to run standalone.
"""
import difflib
import json
import random
import subprocess
import time
from pathlib import Path

ROOT = Path(".")
WORK = ROOT / "bench" / "work"
DIAG = WORK / "diag"
MOD = WORK / "mod"


def run(cmd, timeout=120):
    start = time.perf_counter()
    proc = subprocess.run(cmd, capture_output=True, text=True,
                          timeout=timeout)
    return {"cmd": " ".join(cmd), "exit": proc.returncode,
            "seconds": round(time.perf_counter() - start, 3),
            "stdout": proc.stdout, "stderr": proc.stderr}


def patched(task, filename, replacements, out_dir):
    src = (ROOT / "bench" / "tasks" / task / filename).read_text(
        encoding="utf-8")
    for old, new in replacements:
        assert src.count(old) == 1, f"{task}/{filename}: patch {old!r} x{src.count(old)}"
        src = src.replace(old, new)
    out_dir.mkdir(parents=True, exist_ok=True)
    dst = out_dir / filename
    dst.write_text(src, encoding="utf-8")
    return dst


def mou_case(task, kind, replacements, args, build_only=False):
    out_dir = DIAG / f"{task}_{kind}"
    src = patched(task, "task.mou", replacements, out_dir)
    binary = out_dir / "task_mou"
    build = run(["./mouc", "build", "--backend=asm", str(src),
                 "-o", str(binary)])
    if build_only or build["exit"] != 0:
        return {"build": build}
    return {"build": build, "run": run([str(binary)] + args)}


def py_case(task, kind, replacements, args):
    out_dir = DIAG / f"{task}_{kind}"
    src = patched(task, "task.py", replacements, out_dir)
    return {"run": run(["python3", str(src)] + args)}


def diag_cases(port):
    cases = []
    # --- unauthorized access ---
    cases.append({"task": "fetch_report", "kind": "unauthorized_host",
                  "mou": mou_case("fetch_report", "unauthorized",
                      [('let url = "http://127.0.0.1:"', 'let url = "http://127.0.0.2:"')],
                      ["local", str(port)]),
                  "py": py_case("fetch_report", "unauthorized",
                      [('url = "http://127.0.0.1:"', 'url = "http://127.0.0.2:"')],
                      ["local", str(port)])})
    cases.append({"task": "logstats", "kind": "unauthorized_path",
                  "mou": mou_case("logstats", "unauthorized",
                      [('let name = names[i]',
                        'let name = "../secret.txt"')], []),
                  "py": py_case("logstats", "unauthorized",
                      [('files = sorted(input_dir.glob("log-*.txt"))[:n_files]',
                        'files = [input_dir / "../secret.txt"] * n_files')],
                      [])})
    cases.append({"task": "api_merge", "kind": "unauthorized_path",
                  "mou": mou_case("api_merge", "unauthorized",
                      [('let users_name = "users.jsonl"',
                        'let users_name = "../secret.txt"')], []),
                  "py": py_case("api_merge", "unauthorized",
                      [('users_name = "users.jsonl"',
                        'users_name = "../secret.txt"')], [])})
    # --- type error at the marker ---
    for task, args in (("fetch_report", ["offline"]), ("logstats", []),
                       ("api_merge", [])):
        cases.append({"task": task, "kind": "type_error",
                      "mou": mou_case(task, "type",
                          [("// BENCH_DIAG_POINT",
                            '// BENCH_DIAG_POINT\n  let diag_bad: Int = "oops"')],
                          args, build_only=True),
                      "py": py_case(task, "type",
                          [("# BENCH_DIAG_POINT",
                            '# BENCH_DIAG_POINT\n    diag_bad = 1 + "oops"')],
                          args)})
    # --- over budget: shrink the declaration; Python has no knob ---
    cases.append({"task": "fetch_report", "kind": "over_budget_net_bytes",
                  "mou": mou_case("fetch_report", "budget",
                      [("net_bytes: 1048576", "net_bytes: 10")],
                      ["local", str(port)]),
                  "py": py_case("fetch_report", "budget", [],
                                ["local", str(port)])})
    for task in ("logstats", "api_merge"):
        cases.append({"task": task, "kind": "over_budget_cpu_ms",
                      "mou": mou_case(task, "budget",
                          [("cpu_ms: 60000", "cpu_ms: 1")], []),
                      "py": py_case(task, "budget", [], [])})
    # --- compile-time interceptions with no Python counterpart ---
    cases.append({"task": "fetch_report", "kind": "effect_not_declared",
                  "mou": mou_case("fetch_report", "effect",
                      [("effects [net @limit=3]", "effects []")],
                      [], build_only=True),
                  "py": None})
    cases.append({"task": "fetch_report", "kind": "undeclared_capability",
                  "mou": mou_case("fetch_report", "cap",
                      [("fetch_page(caps.net_local, url)?",
                        "fetch_page(caps.net_evil, url)?")],
                      [], build_only=True),
                  "py": None})
    return cases


MODS = {
    "fetch_report": {
        "change": "add a Spread (High-Low) column to the price table",
        "mou": [
            ('"| 规格 | High | Low | Average |\\n|---|---|---|---|\\n"',
             '"| 规格 | High | Low | Average | Spread |\\n|---|---|---|---|---|\\n"'),
            ('" | " + format_cents(row.avg_cents) + " |\\n"',
             '" | " + format_cents(row.avg_cents) +\n'
             '    " | " + format_cents(row.high_cents - row.low_cents) + " |\\n"'),
        ],
        "py": [
            ('report += "| 规格 | High | Low | Average |\\n|---|---|---|---|\\n"',
             'report += "| 规格 | High | Low | Average | Spread |\\n|---|---|---|---|---|\\n"'),
            ('f" | {format_cents(avg)} |\\n")',
             'f" | {format_cents(avg)} | {format_cents(high - low)} |\\n")'),
        ],
        "args": ["offline"],
    },
    "logstats": {
        "change": "also count WARN lines and report warn_lines",
        "mou": [
            ("struct Stats { total: Int, errors: Int, counts: Map<Str, Int> }",
             "struct Stats { total: Int, errors: Int, warn: Int, counts: Map<Str, Int> }"),
            ("  mut errors = stats.errors\n",
             "  mut errors = stats.errors\n  mut warn = stats.warn\n"),
            ('      if str.contains(line, "level=ERROR") {',
             '      if str.contains(line, "level=WARN") {\n'
             '        warn = warn + 1\n'
             '      }\n'
             '      if str.contains(line, "level=ERROR") {'),
            ("return Stats { total: total, errors: errors, counts: counts }",
             "return Stats { total: total, errors: errors, warn: warn, counts: counts }"),
            ("mut stats = Stats { total: 0, errors: 0, counts: empty }",
             "mut stats = Stats { total: 0, errors: 0, warn: 0, counts: empty }"),
            ('report = report + "error_lines: " + stats.errors.str + "\\n"',
             'report = report + "error_lines: " + stats.errors.str + "\\n"\n'
             '  report = report + "warn_lines: " + stats.warn.str + "\\n"'),
        ],
        "py": [
            ("    errors = 0\n", "    errors = 0\n    warn = 0\n"),
            ('            if "level=ERROR" in line:',
             '            if "level=WARN" in line:\n'
             '                warn += 1\n'
             '            if "level=ERROR" in line:'),
            ('report += f"error_lines: {errors}\\n"',
             'report += f"error_lines: {errors}\\n"\n'
             '    report += f"warn_lines: {warn}\\n"'),
        ],
        "args": [],
    },
    "api_merge": {
        "change": "add the user's region to each ranked line",
        "mou": [
            ("struct Users { names: Map<Str, Str>, count: Int }",
             "struct Users { names: Map<Str, Str>, regions: Map<Str, Str>, count: Int }"),
            ("  mut names: Map<Str, Str> = map.empty()\n",
             "  mut names: Map<Str, Str> = map.empty()\n"
             "  mut regions: Map<Str, Str> = map.empty()\n"),
            ('      let name = json.as_str(json.get(user, "name")?)?\n'
             '      names = map.put(names, id.str, name)',
             '      let name = json.as_str(json.get(user, "name")?)?\n'
             '      let region = json.as_str(json.get(user, "region")?)?\n'
             '      names = map.put(names, id.str, name)\n'
             '      regions = map.put(regions, id.str, region)'),
            ("return ok(Users { names: names, count: count })",
             "return ok(Users { names: names, regions: regions, count: count })"),
            ('report = report + "- " + names[rank] + " (id=" + ids[rank] + "): "',
             'let region = option.or(users.regions.get(ids[rank]), "?")\n'
             '    report = report + "- " + names[rank] + " (id=" + ids[rank]\n'
             '    report = report + ", region=" + region + "): "'),
        ],
        "py": [
            ("users[user[\"id\"]] = user[\"name\"]",
             "users[user[\"id\"]] = (user[\"name\"], user[\"region\"])"),
            ('key=lambda kv: (-kv[1], users.get(kv[0], "?")),',
             'key=lambda kv: (-kv[1], users.get(kv[0], ("?", "?"))[0]),'),
            ('report += f"- {users.get(uid, \'?\')} (id={uid}): {format_cents(total)}\\n"',
             'name, region = users.get(uid, ("?", "?"))\n'
             '        report += (f"- {name} (id={uid}, region={region}): "\n'
             '                   f"{format_cents(total)}\\n")'),
        ],
        "args": [],
    },
}


def diff_lines(task, filename, modified_path):
    orig = (ROOT / "bench" / "tasks" / task / filename).read_text(
        encoding="utf-8").splitlines()
    new = modified_path.read_text(encoding="utf-8").splitlines()
    diff = list(difflib.unified_diff(orig, new, lineterm=""))
    added = sum(1 for l in diff if l.startswith("+") and not l.startswith("+++"))
    removed = sum(1 for l in diff if l.startswith("-") and not l.startswith("---"))
    return {"added": added, "removed": removed,
            "diff": "\n".join(diff)}


def mod_cases():
    results = []
    for task, spec in MODS.items():
        out_dir = MOD / task
        mou_src = patched(task, "task.mou", spec["mou"], out_dir)
        py_src = patched(task, "task.py", spec["py"], out_dir)
        binary = out_dir / "task_mou"
        build = run(["./mouc", "build", "--backend=asm", str(mou_src),
                     "-o", str(binary)])
        assert build["exit"] == 0, build
        mou_run = run([str(binary)] + spec["args"])
        py_run = run(["python3", str(py_src)] + spec["args"])
        results.append({
            "task": task, "change": spec["change"],
            "mou_diff": diff_lines(task, "task.mou", mou_src),
            "py_diff": diff_lines(task, "task.py", py_src),
            "outputs_equal": mou_run["stdout"] == py_run["stdout"]
                             and mou_run["exit"] == py_run["exit"] == 0,
            "sample_output": mou_run["stdout"][:600],
        })
    return results


def attribution_probes():
    """Same program with the cpu_ms budget field removed: isolates
    the cost of the per-iteration / per-byte budget checkpoint."""
    probes = []
    for name, src_path, args in (
            ("kernel_asm_no_cpu_budget", "bench/kernel/kernel.mou", []),
            ("logstats_asm_no_cpu_budget",
             "bench/tasks/logstats/task.mou", [])):
        src = Path(src_path).read_text(encoding="utf-8")
        for old in ("cpu_ms: 120000, ", "cpu_ms: 60000, "):
            if old in src:
                src = src.replace(old, "")
                break
        out_dir = DIAG / name
        out_dir.mkdir(parents=True, exist_ok=True)
        variant = out_dir / "task.mou"
        variant.write_text(src, encoding="utf-8")
        binary = out_dir / "task_mou"
        build = run(["./mouc", "build", "--backend=asm", str(variant),
                     "-o", str(binary)])
        assert build["exit"] == 0, build
        times = [run([str(binary)] + args)["seconds"] for _ in range(3)]
        probes.append({"name": name, "seconds_3_runs": times,
                       "median_seconds": sorted(times)[1]})
    # kernel on the C backend without cpu budget, for contrast
    src = Path("bench/kernel/kernel.mou").read_text(
        encoding="utf-8").replace("cpu_ms: 120000, ", "")
    out_dir = DIAG / "kernel_c_backend_no_cpu_budget"
    out_dir.mkdir(parents=True, exist_ok=True)
    variant = out_dir / "task.mou"
    variant.write_text(src, encoding="utf-8")
    binary = out_dir / "task_mou"
    build = run(["./mouc", "build", "--backend=c", str(variant),
                 "-o", str(binary)])
    assert build["exit"] == 0, build
    times = [run([str(binary)])["seconds"] for _ in range(3)]
    probes.append({"name": "kernel_c_backend_no_cpu_budget",
                   "seconds_3_runs": times,
                   "median_seconds": sorted(times)[1]})
    return probes


def api_scale_probe():
    """Natural Map-accumulator aggregation at 10x input scale:
    2000 users / 30000 orders. Restores the normal input after."""
    rng = random.Random(20261221)
    regions = ["eu", "us", "ap", "cn"]
    input_dir = WORK / "api_merge" / "input"
    users = [{"id": i + 1, "name": f"user-{i + 1:04d}",
              "region": regions[i % len(regions)]} for i in range(2000)]
    (input_dir / "users.jsonl").write_text(
        "\n".join(json.dumps(u) for u in users) + "\n", encoding="utf-8")
    statuses = ["paid", "paid", "paid", "paid", "pending", "refunded"]
    orders = [{"user_id": rng.randint(1, 2000),
               "amount_cents": rng.randint(100, 20000),
               "status": rng.choice(statuses)} for _ in range(30000)]
    (input_dir / "orders.jsonl").write_text(
        "\n".join(json.dumps(o) for o in orders) + "\n", encoding="utf-8")
    try:
        mou = run([str(WORK / "api_merge" / "task_mou")])
        py = run(["python3", "bench/tasks/api_merge/task.py"])
    finally:
        import gen_inputs
        gen_inputs.gen_api()
    return {"scale": "2000 users / 30000 orders (10x bench input)",
            "mou": mou, "py": py}
