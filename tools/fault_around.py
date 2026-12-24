#!/usr/bin/env python3
import argparse
import csv
import datetime
import json
import math
from pathlib import Path
import re
import shutil
import subprocess
import sys

try:
    import pexpect
except ImportError:
    pexpect = None


ROOT = Path(__file__).resolve().parents[1]
POLICIES = ("baseline", "fixed2", "fixed4", "adaptive", "bidirectional")
FIELDS = (
    "timestamp", "phase", "policy", "ablation", "workload", "pages",
    "status", "page_faults", "disk_reads", "pages_mapped",
    "fault_around_pages", "alloc_failures", "ticks", "score",
    "score_weights", "error",
)
METRICS = {
    "faults": "page_faults",
    "disk_reads": "disk_reads",
    "pages_mapped": "pages_mapped",
    "ticks": "ticks",
}
STAT_RE = re.compile(
    r"FAULTSTATS pattern=(\w+) pages=(\d+) faults=(\d+) "
    r"disk_reads=(\d+) mapped=(\d+) around=(\d+) "
    r"allocfail=(\d+) ticks=(\d+) checksum=(\d+)\r?\n"
)


def timestamp():
    return datetime.datetime.now(datetime.timezone.utc).isoformat()


def workloads(pages, include_held_out=True):
    tests = [
        ("training", "disk", 1),
        ("training", "sequential", pages),
        ("training", "random", pages),
        ("training", "sparse", pages),
        ("training", "small", 2),
        ("training", "large", max(pages, 128)),
    ]
    if include_held_out:
        tests.extend([
            ("held_out", "reverse", pages),
            ("held_out", "clustered", pages),
            ("held_out", "strided", pages),
        ])
    tests.extend([
        ("validation", "invalid", 1),
        ("validation", "guard", 1),
    ])
    return tests


def parse_weights(text):
    weights = {"faults": 0.5, "disk_reads": 0.1,
               "pages_mapped": 0.4, "ticks": 0.0}
    if text:
        weights = {}
        for item in text.split(","):
            key, value = item.split("=", 1)
            if key not in METRICS:
                raise ValueError(f"Unknown score metric: {key}")
            weights[key] = float(value)
        if any(not math.isfinite(value) or value < 0
               for value in weights.values()):
            raise ValueError("Score weights must be non-negative")
        if sum(weights.values()) <= 0:
            raise ValueError("At least one score weight must be positive")
    total = sum(weights.values())
    return {key: value / total for key, value in weights.items()}


def relative_score(row, baseline, weights):
    weighted_ratio = 0.0
    for metric, weight in weights.items():
        value = int(row[METRICS[metric]])
        reference = int(baseline[METRICS[metric]])
        if reference == 0:
            ratio = 1.0 if value == 0 else value + 1.0
        else:
            ratio = value / reference
        weighted_ratio += weight * ratio
    return 100.0 / weighted_ratio if weighted_ratio else 0.0


def append_row(rows, phase, policy, ablation, workload, pages, status,
               stats=None, error=""):
    row = {
        "timestamp": timestamp(),
        "phase": phase,
        "policy": policy,
        "ablation": ablation,
        "workload": workload,
        "pages": pages,
        "status": status,
        "page_faults": "",
        "disk_reads": "",
        "pages_mapped": "",
        "fault_around_pages": "",
        "alloc_failures": "",
        "ticks": "",
        "score": "",
        "score_weights": "",
        "error": error.replace("\n", " ")[:600],
    }
    if stats:
        row.update(stats)
    rows.append(row)


def build_policy(policy, ablation, jobs):
    clean = subprocess.run(
        ["make", "clean"], cwd=ROOT, text=True,
        stdout=subprocess.PIPE, stderr=subprocess.STDOUT,
    )
    if clean.returncode:
        return clean.stdout[-4000:]
    build = subprocess.run(
        ["make", f"-j{jobs}", f"FAULT_POLICY={policy}",
         f"FAULT_ABLATION={ablation}", "xv6.img", "fs.img"],
        cwd=ROOT, text=True, stdout=subprocess.PIPE,
        stderr=subprocess.STDOUT,
    )
    return "" if build.returncode == 0 else build.stdout[-4000:]


def run_qemu(rows, qemu_path, test_list, timeout):
    command = [
        "-nographic", "-serial", "stdio", "-monitor", "none",
        "-no-reboot",
        "-drive", f"file={ROOT / 'fs.img'},index=1,media=disk,format=raw",
        "-drive", f"file={ROOT / 'xv6.img'},index=0,media=disk,format=raw",
        "-smp", "2", "-m", "512",
    ]
    child = pexpect.spawn(
        qemu_path, command, cwd=str(ROOT), encoding="utf-8",
        timeout=timeout, echo=False,
    )
    try:
        child.expect(r"\$ ", timeout=timeout)
        for phase, policy, ablation, name, pages in test_list:
            child.sendline(f"faulttest {name} {pages}")
            try:
                if phase == "validation":
                    result = child.expect([
                        rf"FAULTTEST_EXPECTED {re.escape(name)}\r?\n",
                        r"panic:[^\r\n]*\r?\n",
                        r"FAULTTEST_FAIL[^\r\n]*\r?\n",
                        r"\$ ",
                        pexpect.EOF,
                    ], timeout=timeout)
                    if result == 0:
                        child.expect(r"--kill proc\r?\n", timeout=timeout)
                        child.expect(r"\$ ", timeout=timeout)
                        append_row(rows, phase, policy, ablation, name,
                                   pages, "passed")
                    else:
                        text = (child.before or "") + (child.after or "")
                        status = "kernel_crash" if result in (1, 4) else "test_failed"
                        append_row(rows, phase, policy, ablation, name,
                                   pages, status, error=text.strip())
                        if status == "kernel_crash":
                            remaining = test_list[test_list.index(
                                (phase, policy, ablation, name, pages)) + 1:]
                            for later_phase, _, _, later_name, later_pages in remaining:
                                append_row(
                                    rows, later_phase, policy, ablation,
                                    later_name, later_pages, "not_run",
                                    error="QEMU halted during validation",
                                )
                            break
                    continue
                result = child.expect([
                    STAT_RE,
                    r"FAULTTEST_FAIL[^\r\n]*\r?\n",
                    r"panic:[^\r\n]*\r?\n",
                    r"\$ ",
                    pexpect.EOF,
                ], timeout=timeout)
                if result == 0:
                    match = child.match
                    if (match.group(1) != name or
                            int(match.group(2)) != pages):
                        append_row(
                            rows, phase, policy, ablation, name, pages,
                            "test_failed",
                            error=f"Unexpected stats identity: {match.group(0).strip()}",
                        )
                        child.expect(r"\$ ", timeout=timeout)
                        continue
                    stats = {
                        "page_faults": int(match.group(3)),
                        "disk_reads": int(match.group(4)),
                        "pages_mapped": int(match.group(5)),
                        "fault_around_pages": int(match.group(6)),
                        "alloc_failures": int(match.group(7)),
                        "ticks": int(match.group(8)),
                    }
                    child.expect(
                        rf"FAULTTEST_PASS {re.escape(name)}\r?\n",
                        timeout=timeout,
                    )
                    child.expect(r"\$ ", timeout=timeout)
                    append_row(rows, phase, policy, ablation, name,
                               pages, "passed", stats)
                elif result == 1:
                    error = child.after.strip()
                    child.expect(r"\$ ", timeout=timeout)
                    append_row(rows, phase, policy, ablation, name,
                               pages, "test_failed", error=error)
                elif result == 2:
                    append_row(rows, phase, policy, ablation, name,
                               pages, "kernel_crash",
                               error=(child.before + child.after).strip())
                    remaining = test_list[test_list.index(
                        (phase, policy, ablation, name, pages)) + 1:]
                    for later_phase, _, _, later_name, later_pages in remaining:
                        append_row(rows, later_phase, policy, ablation,
                                   later_name, later_pages, "not_run",
                                   error="QEMU halted after kernel panic")
                    break
                elif result == 3:
                    append_row(rows, phase, policy, ablation, name,
                               pages, "test_failed",
                               error=(child.before + child.after).strip())
                else:
                    append_row(rows, phase, policy, ablation, name,
                               pages, "kernel_crash",
                               error=(child.before + child.after).strip())
                    remaining = test_list[test_list.index(
                        (phase, policy, ablation, name, pages)) + 1:]
                    for later_phase, _, _, later_name, later_pages in remaining:
                        append_row(rows, later_phase, policy, ablation,
                                   later_name, later_pages, "not_run",
                                   error="QEMU exited during workload")
                    break
            except pexpect.TIMEOUT:
                text = child.before or ""
                status = "kernel_crash" if "panic:" in text else "timeout"
                append_row(rows, phase, policy, ablation, name, pages,
                           status, error=text)
                remaining = test_list[test_list.index(
                    (phase, policy, ablation, name, pages)) + 1:]
                for later_phase, _, _, later_name, later_pages in remaining:
                    append_row(rows, later_phase, policy, ablation,
                               later_name, later_pages, "not_run",
                               error=f"QEMU stopped after {status}")
                break
    except (pexpect.EOF, pexpect.TIMEOUT) as error:
        return f"QEMU boot failed: {error}; {(child.before or '')[-1500:]}"
    finally:
        child.terminate(force=True)
    return ""


def run_variant(rows, policy, ablation, test_list, args):
    failure = build_policy(policy, ablation, args.jobs)
    if failure:
        for phase, name, pages in test_list:
            append_row(rows, phase, policy, ablation, name, pages,
                       "build_failed", error=failure)
        print(f"{policy}/{ablation}: build failed")
        return

    qemu_result = run_qemu(
        rows, args.qemu, [
            (phase, policy, ablation, name, pages)
            for phase, name, pages in test_list
        ], args.timeout,
    )
    if qemu_result:
        for phase, name, pages in test_list:
            append_row(rows, phase, policy, ablation, name, pages,
                       "kernel_crash", error=qemu_result)
        print(f"{policy}/{ablation}: {qemu_result}")
        return
    statuses = [
        row["status"] for row in rows
        if row["policy"] == policy and row["ablation"] == ablation
    ]
    print(f"{policy}/{ablation}: {statuses.count('passed')}/"
          f"{len(statuses)} workloads passed")


def score_rows(rows, weights):
    references = {
        (row["phase"], row["workload"]): row
        for row in rows
        if row["policy"] == "baseline" and row["ablation"] == "none"
        and row["status"] == "passed"
    }
    for row in rows:
        if row["status"] != "passed" or row["page_faults"] == "":
            continue
        baseline = references.get((row["phase"], row["workload"]))
        if baseline is not None:
            row["score"] = f"{relative_score(row, baseline, weights):.2f}"


def training_ranking(rows, expected_tests):
    scores = {}
    for row in rows:
        if (row["phase"] == "training" and row["ablation"] == "none"
                and row["status"] == "passed" and row["score"]):
            scores.setdefault(row["policy"], []).append(float(row["score"]))
    ranking = {
        policy: sum(values) / len(values)
        for policy, values in scores.items()
        if len(values) == expected_tests
    }
    return ranking


def write_results(path, rows):
    path.parent.mkdir(parents=True, exist_ok=True)
    with path.open("w", newline="", encoding="utf-8") as output:
        writer = csv.DictWriter(output, fieldnames=FIELDS)
        writer.writeheader()
        writer.writerows(rows)


def run_experiments(args):
    if pexpect is None:
        raise RuntimeError("Missing pexpect. Install python3-pexpect.")
    if not shutil.which(args.qemu):
        raise RuntimeError(f"QEMU executable not found: {args.qemu}")
    if args.pages < 1 or args.pages > 512:
        raise ValueError("--pages must be between 1 and 512")
    weights = parse_weights(args.weights)
    tests = workloads(args.pages, not args.no_held_out)
    rows = []

    policies = list(dict.fromkeys(["baseline", *args.policies]))
    for policy in policies:
        run_variant(rows, policy, "none", tests, args)
        score_rows(rows, weights)

    training_count = sum(phase == "training" for phase, _, _ in tests)
    ranking = training_ranking(rows, training_count)
    best_candidate = max(
        (policy for policy in ranking if policy != "baseline"),
        key=lambda policy: ranking[policy],
        default="baseline",
    )
    best = (best_candidate
            if ranking.get(best_candidate, 0) > ranking.get("baseline", 100)
            else "baseline")
    if ranking:
        ordered = sorted(ranking.items(), key=lambda item: item[1],
                         reverse=True)
        print("Training scores (higher is better): " + ", ".join(
            f"{policy}={score:.2f}" for policy, score in ordered
        ))
        print(f"Best candidate selected from training workloads: {best}")

    if not args.no_ablation and best != "baseline":
        variants = {
            "fixed2": ("baseline",),
            "fixed4": ("fixed2", "no_prefetch"),
            "adaptive": ("fixed2", "no_prefetch"),
            "bidirectional": ("fixed2", "no_prefetch"),
        }
        for ablation in variants.get(best, ()):
            run_variant(rows, best, ablation, tests, args)
            score_rows(rows, weights)

    score_rows(rows, weights)
    weights_text = ",".join(
        f"{key}={value:.3f}" for key, value in weights.items()
    )
    for row in rows:
        row["score_weights"] = weights_text
    write_results(args.output, rows)
    heldout = [
        row for row in rows
        if row["phase"] == "held_out" and row["ablation"] == "none"
        and row["policy"] == best and row["score"]
    ]
    if heldout:
        mean = sum(float(row["score"]) for row in heldout) / len(heldout)
        print(f"Held-out score for training-selected {best}: {mean:.2f}")
    print(f"CSV results: {args.output}")
    failures = [row for row in rows if row["status"] != "passed"]
    if failures:
        raise RuntimeError(
            f"{len(failures)} workload/build runs failed; see the CSV"
        )
    print("Scores are configurable experiment scores, not an official course formula.")


def log_ai(args):
    prompt = args.prompt_file.read_text(encoding="utf-8")
    response = args.response_file.read_text(encoding="utf-8")
    result_rows = []
    if args.results and args.results.exists():
        with args.results.open(newline="", encoding="utf-8") as source:
            result_rows = [
                row for row in csv.DictReader(source)
                if row["policy"] == args.policy
            ]
    record = {
        "timestamp": timestamp(),
        "prompt": prompt,
        "response": response,
        "policy": args.policy,
        "experimental_results": result_rows,
    }
    args.output.parent.mkdir(parents=True, exist_ok=True)
    with args.output.open("a", encoding="utf-8") as output:
        output.write(json.dumps(record, ensure_ascii=False) + "\n")
    print(f"AI interaction recorded in {args.output}")


def parse_args(argv):
    if not argv or argv[0] not in ("run", "log-ai"):
        argv = ["run", *argv]
    parser = argparse.ArgumentParser(description="Run xv6 fault-around experiments")
    commands = parser.add_subparsers(dest="command", required=True)

    run = commands.add_parser("run", help="build policies and run QEMU tests")
    run.add_argument("--policies", nargs="+", choices=POLICIES,
                     default=list(POLICIES))
    run.add_argument("--pages", type=int, default=64)
    run.add_argument("--jobs", type=int, default=2)
    run.add_argument("--timeout", type=int, default=60)
    run.add_argument("--qemu", default=shutil.which("qemu-system-i386")
                     or "qemu-system-i386")
    run.add_argument("--weights", default="",
                     help="comma-separated metric=weight values")
    run.add_argument("--output", type=Path,
                     default=ROOT / "results" / "fault_around.csv")
    run.add_argument("--no-held-out", action="store_true")
    run.add_argument("--no-ablation", action="store_true")
    run.set_defaults(func=run_experiments)

    log = commands.add_parser("log-ai", help="append a prompt/response record")
    log.add_argument("--prompt-file", type=Path, required=True)
    log.add_argument("--response-file", type=Path, required=True)
    log.add_argument("--policy", choices=POLICIES, required=True)
    log.add_argument("--results", type=Path,
                     default=ROOT / "results" / "fault_around.csv")
    log.add_argument("--output", type=Path,
                     default=ROOT / "results" / "ai_usage.jsonl")
    log.set_defaults(func=log_ai)
    return parser.parse_args(argv)


def main():
    args = parse_args(sys.argv[1:])
    try:
        args.func(args)
    except (OSError, ValueError, RuntimeError) as error:
        print(f"error: {error}", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
