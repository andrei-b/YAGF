#!/usr/bin/env python3
"""Compare exported inline readers on the same held-out crops, in manifest order."""

import argparse
import json
from pathlib import Path
import re
from statistics import median
from time import perf_counter

from inline_math import MATH_THRESHOLD, REVIEW_THRESHOLD, Reader, latex, ROLES
from train_inline_math import examples, gtdb_pairs


def predict(reader, rows):
    results = []
    for start in range(0, len(rows), 32):
        results.extend(reader.read([image for image, _ in rows[start:start+32]]))
    return results


def paired(reference, current):
    if len(reference) != len(current):
        raise ValueError("unpaired predictions")
    return {
        "count": len(current),
        "correct": sum(current),
        "gained": sum(b and not a for a, b in zip(reference, current)),
        "lost": sum(a and not b for a, b in zip(reference, current)),
    }


def outcomes(rows, outputs, *, top_k=1):
    # As in the original evaluation, a rejected formula counts as an error.
    # Prose is correct only when the context head rejects the crop.
    if top_k < 1:
        raise ValueError("top_k must be positive")
    matches = []
    for (_, labels), output in zip(rows, outputs, strict=True):
        math = output["math"] >= MATH_THRESHOLD
        if not labels:
            matches.append(not math)
        else:
            expected = latex(labels)
            matches.append(math and bool(expected) and any(
                row["text"] == expected for row in output["readings"][:top_k]))
    return matches


def review_coverage(rows, outputs):
    """Measure candidate availability only. The crops have no actual book hints."""
    totals = {"correct_alternatives": 0, "above_cutoff": 0, "with_matching_book": 0}
    for (_, labels), out in zip(rows, outputs, strict=True):
        readings = out["readings"][:5]
        if not labels or out["math"] < MATH_THRESHOLD or len(readings) < 2:
            continue
        expected = latex(labels)
        if not expected or readings[0]["text"] == expected:
            continue
        for entry in readings[1:]:
            if entry["text"] != expected:
                continue
            totals["correct_alternatives"] += 1
            raw = entry["confidence"]
            totals["above_cutoff"] += int(raw >= REVIEW_THRESHOLD)
            totals["with_matching_book"] += int(max(raw, entry.get("book_confidence", 0.)) >= REVIEW_THRESHOLD)
            break
    return totals


def pair_details(rows, outputs, indices):
    """Distinguish a wrong base from a wrong script on single-pair crops."""
    totals = {"count": len(indices), "position": 0, "position_and_index": 0, "base": 0}
    pair = re.compile(r"(\\[a-zA-Z]+|[a-zA-Z0-9])\s*([_^])\{([^{}]+)\}")
    for i in indices:
        out = outputs[i]
        if out["math"] < MATH_THRESHOLD or not out["readings"]:
            continue
        actual = pair.fullmatch(out["readings"][0]["text"])
        expected = pair.fullmatch(latex(rows[i][1]))
        if not actual or not expected:
            continue
        totals["base"] += actual[1] == expected[1]
        totals["position"] += actual[2] == expected[2]
        totals["position_and_index"] += actual[2] == expected[2] and actual[3] == expected[3]
    return totals


def compare(models, ibem, gtdb, repeats):
    rows = ibem + gtdb
    subsets = {"IBEM": list(range(len(ibem))), "GTDB_sub": [], "GTDB_sup": [], "GTDB_prose": []}
    for i, (_, labels) in enumerate(gtdb, len(ibem)):
        role = ROLES[(labels[-1]-1) % len(ROLES)] if labels else "prose"
        subsets["GTDB_" + role].append(i)
    subsets["formulas"] = [i for i, (_, labels) in enumerate(rows) if labels]
    reference = None
    reports = []
    for path in models:
        reader = Reader(path)
        predict(reader, rows[:32])
        times = []
        for _ in range(repeats):
            start = perf_counter()
            outputs = predict(reader, rows)
            times.append(perf_counter()-start)
        current = outcomes(rows, outputs)
        coverage = outcomes(rows, outputs, top_k=5)
        if reference is None:
            reference = current
        reports.append({
            "model": path.name, "bytes": path.stat().st_size,
            "ms_per_crop": round(1000*median(times)/len(rows), 3),
            "formulas_top5": sum(coverage[i] for i in subsets["formulas"]),
            "review_coverage": review_coverage(rows, outputs),
            "pair_details": {name: pair_details(rows, outputs, subsets[name])
                             for name in ("GTDB_sub", "GTDB_sup")},
            "scores": {name: paired([reference[i] for i in indices], [current[i] for i in indices])
                       for name, indices in subsets.items()}
        })
    return reports


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("models", type=Path, nargs="+", help="baseline first")
    parser.add_argument("--manifest", type=Path, required=True, help="IBEM example-candidates.json")
    parser.add_argument("--gtdb", type=Path, required=True)
    parser.add_argument("--additional-gtdb", type=Path,
                        help="report independent GTDB articles from prepare_mixed_inline_verification separately")
    parser.add_argument("--split", choices=("dev", "test"), default="test")
    parser.add_argument("--repeats", type=int, default=3)
    args = parser.parse_args()
    ibem = list(examples(args.manifest, args.split))
    gtdb = list(gtdb_pairs(args.gtdb, args.split))
    if args.repeats < 1 or not ibem or not gtdb or any(not labels for _, labels in ibem):
        parser.error("use positive repeats, labeled IBEM formulas and GTDB pairs")
    reports = compare(args.models, ibem, gtdb, args.repeats)
    report = {"split": args.split, "results": reports}
    if args.additional_gtdb:
        extra = list(gtdb_pairs(args.additional_gtdb, args.split, archive=args.gtdb / "GTDB-1.zip"))
        if not extra:
            parser.error("no additional GTDB samples for this split")
        report["additional_gtdb"] = compare(args.models, [], extra, args.repeats)
    print(json.dumps(report, indent=2))


if __name__ == "__main__":
    main()
