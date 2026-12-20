#!/usr/bin/env python3
"""Turn one or more Artlet compatibility snapshots into a Markdown report."""

import argparse
from collections import defaultdict
import json
from pathlib import Path
import sys

TIERS = ("ERROR", "UNSUPPORTED", "MISSING_FILE", "MISSING_SERVICE", "STUB_DEFAULT", "NO_OP", "PARTIAL", "DENIED")


def load_report(source):
    if source == "-":
        report = json.load(sys.stdin)
    else:
        path = Path(source)
        if path.is_dir():
            path /= "artlet-compat.json"
        report = json.loads(path.read_text(encoding="utf-8"))
    if report.get("schemaVersion") != 1 or report.get("mode") not in {"trace", "counts"}:
        raise ValueError(f"{source} is disabled or not a version 1 compatibility report")
    return report


def cell(value):
    return (
        str(value).replace("|", "\\|").replace("\n", " ").replace("\r", " ").replace("<", "&lt;").replace(">", "&gt;")
    )


def caller(entry, package):
    frames = entry.get("trace", [])
    for frame in frames:
        if package and frame.startswith(package + "."):
            return frame
    return next((f for f in frames if not f.startswith(("android.", "java."))), frames[0] if frames else "")


def render(reports, limit):
    lines = [
        "# Artlet Compatibility Report",
        "",
        "| Run | App | Host | State | Calls | Observed APIs | APIs with Gaps | AIDL Exercised / Registered | Coverage |",
        "|---:|---|---|---|---:|---:|---:|---:|---:|",
    ]
    grouped = defaultdict(list)
    warnings = []
    for index, report in enumerate(reports, 1):
        package = report["packageName"]
        summary, aidl = report["summary"], report["aidl"]
        used, declared = aidl["exercised"], aidl["declared"]
        ratio = f"{used / declared:.1%}" if declared else "—"
        state = "Finished" if report["finished"] else "Running"
        if report["uncaughtError"]:
            state += " (uncaught error)"
        lines.append(
            f"| {index} | {cell(package) or 'unknown'} | {cell(report['hostAbi'])} | {state} | {summary['calls']} | "
            f"{summary['observedApis']} | {summary['apisWithGaps']} | {used} / {declared} | {ratio} |"
        )
        overflow = summary["overflowCalls"] + summary["nativeOverflowCalls"]
        if overflow:
            warnings.append(f"- Run {index} dropped {overflow} call(s) past the entry capacity; gap counts may be understated.")
        if not report["nativeEnabled"]:
            warnings.append(f"- Run {index} did not enable NativeBridge telemetry.")
        for e in report["entries"]:
            if e["tier"] not in ("HANDLED", "DENIED"):
                grouped[e["api"], e["tier"]].append((package, e))

    lines.extend(
        [
            "",
            (
                "AIDL coverage reflects only methods invoked on interfaces registered during the run, "
                "not overall Android SDK completeness. A single request may traverse multiple observation points, "
                "and reported gaps may reflect optional capability probes by the app."
            ),
            "",
            *warnings,
        ]
    )
    lines.extend(
        [
            "",
            "## Call Distribution",
            "",
            "DENIED indicates calls rejected by guest permission policy. Denied calls are retained in JSON and excluded from compatibility gaps.",
            "",
            "| Run | HANDLED | DENIED | PARTIAL | NO_OP | STUB_DEFAULT | MISSING_SERVICE | MISSING_FILE | UNSUPPORTED | ERROR |",
            "|---:|---:|---:|---:|---:|---:|---:|---:|---:|---:|",
        ]
    )
    for index, report in enumerate(reports, 1):
        counts = report["summary"]["callsByTier"]
        cells = (str(counts.get(t, 0)) for t in ("HANDLED", *reversed(TIERS)))
        lines.append(f"| {index} | " + " | ".join(cells) + " |")

    native = []
    for index, report in enumerate(reports, 1):
        counts = defaultdict(int)
        for entry in report["entries"]:
            api = entry["api"]
            if entry.get("kind") != "native":
                continue
            if api.startswith("ELF:"):
                key = "ELF"
            elif api.startswith(("dlsym#", "dlvsym#")):
                key = "lookup"
            elif api.startswith("Linux.") and ".syscall#" in api:
                key = "syscall"
            elif api.startswith("libc#"):
                key = entry["tier"]
            else:
                continue
            counts[key] += entry["calls"]
        if counts:
            names = ("ELF", "lookup", "syscall", "PARTIAL", "DENIED", "UNSUPPORTED", "STUB_DEFAULT", "NO_OP")
            native.append(f"| {index} | " + " | ".join(str(counts[k]) for k in names) + " |")
    if native:
        lines.extend([
            "",
            "## Native Compatibility",
            "",
            "Counted by invocation. Failed dynamic symbol lookups may come from optional feature probes. Policy denials are listed separately.",
            "",
            "| Run | Missing ELF Imports | Lookup Misses | Unsupported Syscalls | Partial | Denied | ENOSYS | Stub Default | No-Op |",
            "|---:|---:|---:|---:|---:|---:|---:|---:|---:|",
            *native,
        ])

    lines.extend(
        [
            "",
            "## Compatibility Gaps",
            "",
            "Sorted by affected apps, runs, and total call count in descending order. Call sites prefer application stack frames.",
            "",
            "| API | Tier | Apps | Runs | Calls | Sample Call Site |",
            "|---|---|---:|---:|---:|---|",
        ]
    )
    issues = []
    for (api, tier), rows in grouped.items():
        packages = {pkg for pkg, _ in rows if pkg}
        calls = sum(e["calls"] for _, e in rows)
        frame = next((caller(e, pkg) for pkg, e in rows if e.get("trace")), "—")
        issues.append((-len(packages), -len(rows), -calls, api, tier, frame))
    for apps, runs, calls, api, tier, frame in sorted(issues)[:limit]:
        lines.append(f"| {cell(api)} | {cell(tier)} | {-apps} | {-runs} | {-calls} | {cell(frame)} |")
    if len(issues) > limit:
        lines += ["", f"Showing {limit} of {len(issues)} entries. Increase --limit to view more."]
    if len(reports) == 1:
        lines += ["", "## AIDL Interface Breakdown", "", "| Interface | Declared Methods | Exercised | With Gaps |", "|---|---:|---:|---:|"]
        for name, counts in sorted(reports[0]["aidl"]["interfaces"].items()):
            lines.append(f"| {cell(name)} | {counts['declared']} | {counts['exercised']} | {counts['withGaps']} |")
    return "\n".join(lines) + "\n"


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("sources", nargs="+", help="data directories, JSON reports or - for a live ctl snapshot")
    parser.add_argument("-o", "--output", type=Path, help="Markdown file (default stdout)")
    parser.add_argument("--limit", type=int, default=30, help="maximum number of gap rows")
    parser.add_argument(
        "--fail-on", choices=TIERS, action="append", default=[], help="exit 1 for this tier, repeatable"
    )
    args = parser.parse_args()
    if args.limit < 1:
        parser.error("--limit must be positive")
    try:
        reports = [load_report(s) for s in args.sources]
        markdown = render(reports, args.limit)
        if args.output:
            for source in args.sources:
                path = Path(source)
                if path.is_dir():
                    path /= "artlet-compat.json"
                if source != "-" and args.output.resolve() == path.resolve():
                    parser.error("output would replace an input report")
            args.output.write_text(markdown, encoding="utf-8")
        else:
            print(markdown, end="")
        return int(any(r["summary"]["callsByTier"].get(tier, 0) for r in reports for tier in args.fail_on))
    except (OSError, ValueError, KeyError, TypeError, AttributeError) as error:
        parser.error(f"invalid report or output: {error}")


if __name__ == "__main__":
    sys.exit(main())
