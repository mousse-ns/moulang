#!/usr/bin/env python3
"""M7 bench runner: task equivalence, race timings, diagnostics.

Offline (local HTTP server on 127.0.0.1 only). Run from repo root:
  sh bench/run_bench.sh            # full, ~4 minutes
  sh bench/run_bench.sh --quick    # 3 rounds, skips selfhost compile
Writes bench/results/results.json and prints a summary table.
Every timing is the median of ROUNDS fresh processes on this
machine; peak RSS is the child's ru_maxrss from wait4 via the tiny
bench/measure.c helper (no /usr/bin/time here, and measuring from
Python floors every child at the runner's own RSS). Page cache is warm after
the build/verify phase: "startup" numbers are warm-cache process
start, not cold-cache.
"""
import json
import os
import platform
import statistics
import subprocess
import sys
import tempfile
import time
from pathlib import Path

sys.path.insert(0, "bench")
import diag
import gen_inputs

ROOT = Path(".")
WORK = ROOT / "bench" / "work"
RESULTS = ROOT / "bench" / "results"
PORT = 18765
QUICK = "--quick" in sys.argv
ROUNDS = 3 if QUICK else 7


MEASURE = str(WORK / "measure")


def run_once(cmd):
    """One fresh process via bench/measure.c; returns
    (wall_seconds, peak_rss_kb, exit, stdout, stderr)."""
    with tempfile.NamedTemporaryFile(delete=False) as out_f, \
            tempfile.NamedTemporaryFile(delete=False) as err_f:
        out_path, err_path = out_f.name, err_f.name
    try:
        proc = subprocess.run([MEASURE, out_path, err_path, "--"] + cmd,
                              capture_output=True, text=True)
        wall_s, rss_kb, code = proc.stdout.split()
        stdout = Path(out_path).read_text(encoding="utf-8",
                                          errors="replace")
        stderr = Path(err_path).read_text(encoding="utf-8",
                                          errors="replace")
        return float(wall_s), int(rss_kb), int(code), stdout, stderr
    finally:
        os.unlink(out_path)
        os.unlink(err_path)


def timed(label, cmd, rounds=ROUNDS):
    walls, rss, exits = [], [], []
    for _ in range(rounds):
        wall, peak, code, _, _ = run_once(cmd)
        walls.append(wall)
        rss.append(peak)
        exits.append(code)
    result = {"label": label, "cmd": " ".join(cmd), "rounds": rounds,
              "median_s": round(statistics.median(walls), 4),
              "min_s": round(min(walls), 4),
              "max_s": round(max(walls), 4),
              "median_peak_rss_kb": int(statistics.median(rss)),
              "exits": exits, "walls_s": [round(w, 4) for w in walls]}
    print(f"  {label:<46} median {result['median_s']:>8.4f}s  "
          f"rss {result['median_peak_rss_kb'] / 1024:>7.1f} MiB")
    return result


def sh(cmd):
    proc = subprocess.run(cmd, capture_output=True, text=True)
    assert proc.returncode == 0, f"{cmd}\n{proc.stdout}\n{proc.stderr}"
    return proc


def loc(path):
    lines = Path(path).read_text(encoding="utf-8").splitlines()
    code = [l for l in lines if l.strip()
            and not l.strip().startswith(("//", "#", "/*", "*"))]
    return {"wc_l": len(lines), "nonblank_noncomment": len(code),
            "bytes": Path(path).stat().st_size}


def main():
    RESULTS.mkdir(parents=True, exist_ok=True)
    for task in ("fetch_report", "logstats", "api_merge", "kernel"):
        (WORK / task).mkdir(parents=True, exist_ok=True)
    gen_inputs.gen_logs()
    gen_inputs.gen_api()

    env = {"uname": platform.platform(),
           "cpu": next((l.split(":", 1)[1].strip() for l in
                        Path("/proc/cpuinfo").read_text().splitlines()
                        if l.startswith("model name")), "?"),
           "nproc": os.cpu_count(),
           "python": platform.python_version(),
           "cc": sh(["cc", "--version"]).stdout.splitlines()[0],
           "as": sh(["as", "--version"]).stdout.splitlines()[0],
           "rounds": ROUNDS, "quick": QUICK}
    print("env:", json.dumps(env))

    print("== build ==")
    sh(["cc", "-O2", "-o", MEASURE, "bench/measure.c"])
    for task in ("fetch_report", "logstats", "api_merge"):
        sh(["./mouc", "build", "--backend=asm",
            f"bench/tasks/{task}/task.mou", "-o", str(WORK / task / "task_mou")])
        sh(["./mouc", "build", "--backend=c",
            f"bench/tasks/{task}/task.mou",
            "-o", str(WORK / task / "task_mou_c")])
    sh(["cc", "-O2", "-o", str(WORK / "logstats" / "task_c"),
        "bench/tasks/logstats/task.c"])
    sh(["./mouc", "build", "--backend=asm", "bench/kernel/kernel.mou",
        "-o", str(WORK / "kernel" / "kernel_mou")])
    sh(["./mouc", "build", "--backend=c", "bench/kernel/kernel.mou",
        "-o", str(WORK / "kernel" / "kernel_mou_c")])
    sh(["cc", "-O2", "-o", str(WORK / "kernel" / "kernel_c"),
        "bench/kernel/kernel.c"])

    print("== equivalence (stdout + report file, byte-identical) ==")
    equivalence = {}
    report_file = {"fetch_report": "report.md", "logstats": "summary.md",
                   "api_merge": "report.md"}
    for task in ("fetch_report", "logstats", "api_merge"):
        mou = sh([str(WORK / task / "task_mou")])
        mou_report = (WORK / task / report_file[task]).read_bytes()
        py = sh(["python3", f"bench/tasks/{task}/task.py"])
        py_report = (WORK / task / report_file[task]).read_bytes()
        mou_c = sh([str(WORK / task / "task_mou_c")])
        equivalence[task] = {
            "stdout_equal": mou.stdout == py.stdout == mou_c.stdout,
            "report_equal": mou_report == py_report,
            "output": mou.stdout}
        print(f"  {task}: stdout_equal={equivalence[task]['stdout_equal']}"
              f" report_equal={equivalence[task]['report_equal']}")
        assert equivalence[task]["stdout_equal"]
        assert equivalence[task]["report_equal"]
    log_c = sh([str(WORK / "logstats" / "task_c")])
    equivalence["logstats_c"] = {"stdout_equal":
                                 log_c.stdout == equivalence["logstats"]["output"]}
    kernel_outs = {sh([str(WORK / "kernel" / "kernel_mou")]).stdout,
                   sh([str(WORK / "kernel" / "kernel_mou_c")]).stdout,
                   sh([str(WORK / "kernel" / "kernel_c")]).stdout,
                   sh(["python3", "bench/kernel/kernel.py"]).stdout}
    equivalence["kernel"] = {"stdout_equal": len(kernel_outs) == 1,
                             "output": kernel_outs.pop()}
    print(f"  logstats_c equal={equivalence['logstats_c']['stdout_equal']}"
          f" kernel equal={equivalence['kernel']['stdout_equal']}")

    server = subprocess.Popen(
        ["python3", "-m", "http.server", str(PORT), "--bind", "127.0.0.1",
         "--directory", "bench/tasks/fetch_report"],
        stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    try:
        for _ in range(50):
            probe = subprocess.run(
                ["python3", "-c",
                 f"import urllib.request;urllib.request.urlopen("
                 f"'http://127.0.0.1:{PORT}/input.html',timeout=2)"],
                capture_output=True)
            if probe.returncode == 0:
                break
            time.sleep(0.1)
        else:
            raise RuntimeError("local HTTP server did not start")
        mou_local = sh([str(WORK / "fetch_report" / "task_mou"), "local", str(PORT)])
        py_local = sh(["python3", "bench/tasks/fetch_report/task.py",
                       "local", str(PORT)])
        equivalence["fetch_report_local_fetch"] = {
            "stdout_equal": mou_local.stdout == py_local.stdout}
        print(f"  fetch_report local fetch equal="
              f"{equivalence['fetch_report_local_fetch']['stdout_equal']}")
        assert equivalence["fetch_report_local_fetch"]["stdout_equal"]

        print("== race: runtime (median of %d) ==" % ROUNDS)
        race = {}
        race["fetch_report_offline_mou_asm"] = timed(
            "fetch_report offline mou(asm)", [str(WORK / "fetch_report" / "task_mou")])
        race["fetch_report_offline_py"] = timed(
            "fetch_report offline py", ["python3", "bench/tasks/fetch_report/task.py"])
        race["fetch_report_local_fetch_mou_asm"] = timed(
            "fetch_report local-fetch mou(asm)",
            [str(WORK / "fetch_report" / "task_mou"), "local", str(PORT)])
        race["fetch_report_local_fetch_py"] = timed(
            "fetch_report local-fetch py",
            ["python3", "bench/tasks/fetch_report/task.py", "local", str(PORT)])
        race["logstats_mou_asm"] = timed(
            "logstats 40k lines mou(asm)",
            [str(WORK / "logstats" / "task_mou")])
        race["logstats_mou_c_backend"] = timed(
            "logstats 40k lines mou(C backend)",
            [str(WORK / "logstats" / "task_mou_c")])
        race["logstats_py"] = timed(
            "logstats 40k lines py",
            ["python3", "bench/tasks/logstats/task.py"])
        race["logstats_c"] = timed(
            "logstats 40k lines C", [str(WORK / "logstats" / "task_c")])
        race["api_merge_mou_asm"] = timed(
            "api_merge 200u/3k orders mou(asm)",
            [str(WORK / "api_merge" / "task_mou")])
        race["api_merge_py"] = timed(
            "api_merge 200u/3k orders py",
            ["python3", "bench/tasks/api_merge/task.py"])
        race["kernel_mou_asm"] = timed(
            "kernel 2M iters mou(asm)",
            [str(WORK / "kernel" / "kernel_mou")])
        race["kernel_mou_c_backend"] = timed(
            "kernel 2M iters mou(C backend)",
            [str(WORK / "kernel" / "kernel_mou_c")])
        race["kernel_py"] = timed(
            "kernel 2M iters py", ["python3", "bench/kernel/kernel.py"])
        race["kernel_c"] = timed(
            "kernel 2M iters C -O2", [str(WORK / "kernel" / "kernel_c")])
        print("== race: startup (kernel n=0, warm cache) ==")
        race["startup_mou_asm"] = timed(
            "startup mou(asm)", [str(WORK / "kernel" / "kernel_mou"), "0"])
        race["startup_py"] = timed(
            "startup py", ["python3", "bench/kernel/kernel.py", "0"])
        race["startup_c"] = timed(
            "startup C", [str(WORK / "kernel" / "kernel_c"), "0"])

        print("== race: compile ==")
        compile_race = {}
        compile_race["mouc_asm_logstats"] = timed(
            "mouc asm build logstats.mou (medium)",
            ["./mouc", "build", "--backend=asm",
             "bench/tasks/logstats/task.mou",
             "-o", str(WORK / "logstats" / "task_mou")])
        compile_race["mouc_c_logstats"] = timed(
            "mouc C build logstats.mou (incl. cc)",
            ["./mouc", "build", "--backend=c",
             "bench/tasks/logstats/task.mou",
             "-o", str(WORK / "logstats" / "task_mou_c")])
        compile_race["cc_logstats_c"] = timed(
            "cc -O2 logstats task.c (equivalent C)",
            ["cc", "-O2", "-o", str(WORK / "logstats" / "task_c"),
             "bench/tasks/logstats/task.c"])
        compile_race["mouc_asm_kernel"] = timed(
            "mouc asm build kernel.mou",
            ["./mouc", "build", "--backend=asm", "bench/kernel/kernel.mou",
             "-o", str(WORK / "kernel" / "kernel_mou")])
        compile_race["cc_kernel_c"] = timed(
            "cc -O2 kernel.c",
            ["cc", "-O2", "-o", str(WORK / "kernel" / "kernel_c"),
             "bench/kernel/kernel.c"])
        compile_race["cc_bootstrap"] = timed(
            "cc -O2 bootstrap/main.c (C compiler, 4468 lines)",
            ["cc", "-std=c11", "-Wall", "-Wextra", "-Werror", "-O2",
             "-o", str(WORK / "kernel" / "mouc_cc"), "bootstrap/main.c"])
        if not QUICK:
            compile_race["mouc_asm_selfhost"] = timed(
                "mouc asm build selfhost/main.mou (6801 lines, itself)",
                ["./mouc", "build", "--backend=asm", "selfhost/main.mou",
                 "-o", str(WORK / "kernel" / "mouc_self")])

        print("== diagnostics injection ==")
        diag_cases = diag.diag_cases(PORT)
        for case in diag_cases:
            mou = case["mou"].get("run", case["mou"]["build"])
            py = case["py"]["run"] if case["py"] else None
            print(f"  {case['task']}/{case['kind']}: mou exit "
                  f"{mou['exit']}, py exit {py['exit'] if py else 'n/a'}")
    finally:
        server.terminate()
        server.wait(timeout=5)

    print("== modification surface ==")
    mods = diag.mod_cases()
    for mod in mods:
        print(f"  {mod['task']}: mou +{mod['mou_diff']['added']}"
              f"/-{mod['mou_diff']['removed']}  py "
              f"+{mod['py_diff']['added']}/-{mod['py_diff']['removed']}"
              f"  outputs_equal={mod['outputs_equal']}")
        assert mod["outputs_equal"]

    print("== attribution + scale probes ==")
    probes = diag.attribution_probes()
    for probe in probes:
        print(f"  {probe['name']}: median {probe['median_seconds']}s")
    scale = diag.api_scale_probe()
    print(f"  api scale probe: mou exit {scale['mou']['exit']} "
          f"({scale['mou']['seconds']}s), py exit {scale['py']['exit']} "
          f"({scale['py']['seconds']}s)")

    # leave correct reports/inputs behind after diag/mod/scale runs
    gen_inputs.gen_logs()
    gen_inputs.gen_api()
    for task in ("fetch_report", "logstats", "api_merge"):
        sh([str(WORK / task / "task_mou")])

    sizes = {}
    for label, path in (
            ("fetch_report task_mou (asm)", WORK / "fetch_report" / "task_mou"),
            ("fetch_report task_mou_c (C backend)", WORK / "fetch_report" / "task_mou_c"),
            ("logstats task_mou (asm)", WORK / "logstats" / "task_mou"),
            ("logstats task_c", WORK / "logstats" / "task_c"),
            ("api_merge task_mou (asm)", WORK / "api_merge" / "task_mou"),
            ("kernel_mou (asm)", WORK / "kernel" / "kernel_mou"),
            ("kernel_mou_c (C backend)", WORK / "kernel" / "kernel_mou_c"),
            ("kernel_c", WORK / "kernel" / "kernel_c"),
            ("mouc (selfhost, asm-built)", ROOT / "mouc"),
            ("bootstrap mouc (cc-built C)", ROOT / "bootstrap" / "mouc"),
            ("python3 interpreter", Path(sys.executable).resolve())):
        sizes[label] = Path(path).stat().st_size
    print("== sizes ==")
    for label, size in sizes.items():
        print(f"  {label:<34} {size:>10} bytes")

    locs = {}
    for task in ("fetch_report", "logstats", "api_merge"):
        locs[task] = {"mou": loc(f"bench/tasks/{task}/task.mou"),
                      "py": loc(f"bench/tasks/{task}/task.py")}
    locs["logstats"]["c"] = loc("bench/tasks/logstats/task.c")
    locs["kernel"] = {"mou": loc("bench/kernel/kernel.mou"),
                      "py": loc("bench/kernel/kernel.py"),
                      "c": loc("bench/kernel/kernel.c")}
    print("== loc ==")
    print(json.dumps(locs, indent=1))

    results = {"env": env, "equivalence": equivalence, "race": race,
               "compile_race": compile_race, "sizes_bytes": sizes,
               "loc": locs, "diag_cases": diag_cases, "mods": mods,
               "attribution_probes": probes, "api_scale_probe": scale}
    (RESULTS / "results.json").write_text(
        json.dumps(results, indent=1, ensure_ascii=False),
        encoding="utf-8")
    print(f"wrote {RESULTS / 'results.json'}")


if __name__ == "__main__":
    main()
