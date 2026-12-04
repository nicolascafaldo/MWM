"""Reporting utilities (console tables and JSON export) for mutation runs."""

from __future__ import annotations

import json
from collections import defaultdict
from dataclasses import asdict, dataclass
from pathlib import Path
from typing import Sequence

from .operators import Mutant
from .runner import MutantStatus


@dataclass(frozen=True)
class MutantResult:
    mutant: Mutant
    status: MutantStatus
    elapsed_sec: float
    detail: str = ""


def compute_summary(results: Sequence[MutantResult]) -> dict:
    by_status: dict[str, int] = defaultdict(int)
    per_file: dict[str, dict[str, int]] = defaultdict(lambda: defaultdict(int))
    per_op: dict[str, dict[str, int]] = defaultdict(lambda: defaultdict(int))

    for r in results:
        st = r.status.value
        by_status[st] += 1
        pf = per_file[r.mutant.rel_path]
        po = per_op[r.mutant.operator]
        pf["total"] += 1
        po["total"] += 1
        if r.status.is_killed:
            pf["killed"] += 1
            po["killed"] += 1
            if r.status == MutantStatus.KILLED_TIMEOUT:
                pf["timeout"] += 1
        elif r.status == MutantStatus.SURVIVED:
            pf["survived"] += 1
            po["survived"] += 1
        elif r.status == MutantStatus.EQUIVALENT:
            pf["equivalent"] += 1
            po["equivalent"] += 1
        elif r.status == MutantStatus.COMPILE_ERROR:
            pf["compile_error"] += 1
            po["compile_error"] += 1
        else:
            pf["infra_error"] += 1
            po["infra_error"] += 1

    killed = sum(1 for r in results if r.status.is_killed)
    survived = by_status[MutantStatus.SURVIVED.value]
    equivalent = by_status[MutantStatus.EQUIVALENT.value]
    compile_errors = by_status[MutantStatus.COMPILE_ERROR.value]
    infra_errors = by_status[MutantStatus.INFRA_ERROR.value]
    valid = killed + survived
    score = (100.0 * killed / valid) if valid > 0 else 100.0

    return {
        "total": len(results),
        "valid": valid,
        "killed": killed,
        "survived": survived,
        "equivalent": equivalent,
        "compile_errors": compile_errors,
        "infra_errors": infra_errors,
        "score_pct": round(score, 2),
        "by_status": dict(by_status),
        "per_file": {k: dict(v) for k, v in sorted(per_file.items())},
        "per_operator": {k: dict(v) for k, v in sorted(per_op.items())},
    }


def format_console_report(
    results: Sequence[MutantResult],
    *,
    total_wall_sec: float,
    show_survivors: int = 40,
) -> str:
    summary = compute_summary(results)
    lines: list[str] = []
    lines.append("")
    lines.append("=" * 84)
    lines.append("ModernWM C11 Mutation Testing Report")
    lines.append("=" * 84)
    lines.append(
        f"Score: {summary['score_pct']:.2f}%  "
        f"({summary['killed']}/{summary['valid']} valid killed, "
        f"{summary['survived']} survived, "
        f"{summary['equivalent']} equiv[TCE], "
        f"{summary['compile_errors']} compile errors, "
        f"{summary['infra_errors']} infra errors)"
    )

    bs = summary["by_status"]
    lines.append(
        "Kill breakdown: "
        f"assert={bs.get('KILLED_ASSERT', 0)}, "
        f"asan={bs.get('KILLED_ASAN', 0)}, "
        f"ubsan={bs.get('KILLED_UBSAN', 0)}, "
        f"signal={bs.get('KILLED_SIGNAL', 0)}, "
        f"timeout={bs.get('KILLED_TIMEOUT', 0)}  "
        f"[wall={total_wall_sec:.2f}s]"
    )

    lines.append("")
    lines.append(
        f"{'Module':<34} {'Valid':>5} {'Kill':>5} {'Surv':>5} {'Equiv':>5} {'CErr':>5} {'T/O':>4} {'Score':>8}"
    )
    lines.append("-" * 84)
    for rel, stats in summary["per_file"].items():
        k = stats.get("killed", 0)
        s = stats.get("survived", 0)
        eq = stats.get("equivalent", 0)
        ce = stats.get("compile_error", 0)
        to = stats.get("timeout", 0)
        v = k + s
        sc = (100.0 * k / v) if v > 0 else 100.0
        lines.append(f"{rel:<34} {v:>5} {k:>5} {s:>5} {eq:>5} {ce:>5} {to:>4} {sc:>7.2f}%")

    lines.append("")
    lines.append(f"{'Operator':<10} {'Valid':>5} {'Kill':>5} {'Surv':>5} {'Equiv':>5} {'CErr':>5} {'Score':>8}")
    lines.append("-" * 52)
    for op, stats in summary["per_operator"].items():
        k = stats.get("killed", 0)
        s = stats.get("survived", 0)
        eq = stats.get("equivalent", 0)
        ce = stats.get("compile_error", 0)
        v = k + s
        sc = (100.0 * k / v) if v > 0 else 100.0
        lines.append(f"{op:<10} {v:>5} {k:>5} {s:>5} {eq:>5} {ce:>5} {sc:>7.2f}%")

    survivors = [r for r in results if r.status == MutantStatus.SURVIVED]
    if survivors and show_survivors != 0:
        limit = len(survivors) if show_survivors < 0 else min(len(survivors), show_survivors)
        lines.append("")
        lines.append(f"Surviving mutants (showing {limit} of {len(survivors)}):")
        for r in survivors[:limit]:
            m = r.mutant
            lines.append(
                f"  [{m.mutant_id}] {m.rel_path}:{m.line}:{m.col} "
                f"({m.original!r} -> {m.replacement!r}) | {m.line_text}"
            )

    infra = [r for r in results if r.status == MutantStatus.INFRA_ERROR]
    if infra:
        lines.append("")
        lines.append(f"Infrastructure errors ({len(infra)}):")
        for r in infra[:10]:
            lines.append(f"  [{r.mutant.mutant_id}] {r.detail}")

    lines.append("=" * 84)
    return "\n".join(lines)


def write_json_report(
    out_path: Path,
    results: Sequence[MutantResult],
    *,
    meta: dict,
) -> None:
    payload = {
        "meta": meta,
        "summary": compute_summary(results),
        "results": [
            {
                "mutant": asdict(r.mutant),
                "status": r.status.value,
                "elapsed_sec": round(r.elapsed_sec, 4),
                "detail": r.detail,
            }
            for r in results
        ],
    }
    out_path.parent.mkdir(parents=True, exist_ok=True)
    with open(out_path, "w", encoding="utf-8") as fh:
        json.dump(payload, fh, indent=2)
