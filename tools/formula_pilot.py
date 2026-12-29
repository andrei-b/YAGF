#!/usr/bin/env python3
"""Build and score a counterbalanced manual versus assisted formula pilot."""
import argparse
import base64
from collections import defaultdict
import hashlib
import json
from pathlib import Path
import random
import re
from statistics import median

from benchmark_formula_crops import strip_terminal_punctuation
from benchmark_old_scans_math import official_renderer, rendered_successfully, write_json


def read_cases(directory, first, second):
    cases = {}
    readers = [json.loads(path.read_text()) for path in (first, second)]
    if [reader["engine"] for reader in readers] != ["unimernet", "paddle"]:
        raise ValueError("Supply UniMERNet predictions first and Paddle predictions second")
    for line in (directory / "rules.jsonl").read_text().splitlines():
        if not line.strip():
            continue
        rule = json.loads(line)
        key = rule["id"]
        if key in cases or Path(key).name != key or rule["kind"] not in {"inline", "display", "multiline"}:
            raise ValueError(f"Invalid or duplicate pilot rule {key}")
        crop = (directory / "images" / f"{key}.png").read_bytes()
        digest = hashlib.sha256(crop).hexdigest()
        readings = []
        for reader in readers:
            sample = reader["samples"][key]
            if sample["image_sha256"] != digest or sample["reference"] != rule["math"] or sample["book"] != rule["book"]:
                raise ValueError(f"Crops or references differ for {key}")
            readings.append(reader["predictions"][key])
        cases[key] = {"id": key, "book": rule["book"], "kind": rule["kind"], "page": rule["source_page"],
                      "image": base64.b64encode(crop).decode("ascii"), "reference": rule["math"],
                      "first": readings[0], "second": readings[1]}
    return cases


def assignments(cases):
    strata = defaultdict(list)
    for key, row in sorted(cases.items()):
        strata[row["book"], row["kind"]].append(key)
    randomizer = random.Random(29)
    order, assisted = [], set()
    for group in sorted(strata):
        keys = strata[group]
        randomizer.shuffle(keys)
        assisted.update(keys[len(order) % 2::2])
        order.extend(keys)
    randomizer.shuffle(order)
    return {group: [{"id": key, "mode": "assisted" if (key in assisted) == (group == "A")
                     else "manual"} for key in order] for group in ("A", "B")}


def protocol(cases):
    groups = assignments(cases)
    data = {"cases": cases, "assignments": groups}
    fingerprint = hashlib.sha256(json.dumps(data, sort_keys=True).encode()).hexdigest()
    return fingerprint, groups


def prepare(cases, args):
    fingerprint, groups = protocol(cases)
    public = {key: {field: value for field, value in case.items() if field != "reference"}
              for key, case in cases.items()}
    payload = json.dumps({"pilot": fingerprint, "cases": public, "assignments": groups}).replace("<", "\\u003c")
    template = Path(__file__).with_suffix(".html").read_text()
    katex = args.katex.read_text()
    if "</script" in katex.lower():
        raise ValueError("The KaTeX bundle contains an HTML script terminator")
    args.output.parent.mkdir(parents=True, exist_ok=True)
    args.output.write_text(re.sub(r"__PILOT_DATA__|__KATEX_BUNDLE__", lambda token:
                                  payload if token.group() == "__PILOT_DATA__" else katex, template))


def edit_count(first, second):
    tokens = re.compile(r"\\[a-zA-Z]+|\\.|[^\s]")
    left, right = tokens.findall(first), tokens.findall(second)
    previous = list(range(len(right) + 1))
    for i, token in enumerate(left, 1):
        row = [i]
        for j, other in enumerate(right, 1):
            row.append(min(previous[j] + 1, row[-1] + 1, previous[j - 1] + (token != other)))
        previous = row
    return previous[-1]


def summarize(rows):
    return {group: {"trials": len(values), "submitted": sum(row["submitted"] for row in values),
                     "correct": sum(row["correct"] for row in values),
                     "paddle_requests": sum(row["requested_paddle"] for row in values),
                     "paddle_drafts_used": sum(row["used_paddle"] for row in values),
                     "median_active_seconds": round(median(row["active_seconds"] for row in values), 2),
                     "median_with_model_seconds": round(median(row["total_seconds"] for row in values), 2)}
            for group, values in rows.items()}


def paired_times(trials):
    by_mode = {}
    for mode, rows in trials.items():
        by_crop = defaultdict(list)
        for row in rows:
            if row["submitted"]:
                by_crop[row["id"]].append(row)
        by_mode[mode] = by_crop
    manual, assisted = by_mode.get("manual", {}), by_mode.get("assisted", {})
    shared = manual.keys() & assisted.keys()
    if not shared:
        return {"crops": 0}
    delta = {}
    for field in ("active_seconds", "total_seconds"):
        differences = [median(row[field] for row in manual[key]) - median(row[field] for row in assisted[key])
                       for key in shared]
        delta[field] = round(median(differences), 2)
    return {"crops": len(shared), "median_seconds_saved": delta}


def report(cases, args):
    fingerprint, groups = protocol(cases)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    renderer = official_renderer(args.renderer, args.output.parent, args.chrome)
    def equivalent(reference, hypothesis):
        if not hypothesis:
            return False
        if reference == hypothesis:
            return True
        src, dst = map(renderer.render_equation, (reference, hypothesis))
        return (rendered_successfully(src) and rendered_successfully(dst) and
                renderer.compare_rendered_equations(src, dst) and renderer.compare_rendered_equations(dst, src))

    automatic = []
    for key, row in cases.items():
        reference = strip_terminal_punctuation(row["reference"])
        if not rendered_successfully(renderer.render_equation(reference)):
            raise ValueError(f"Reference LaTeX cannot render for {key}")
        first, second = (strip_terminal_punctuation(row[reader].get("latex", "")) for reader in ("first", "second"))
        first_correct, second_correct = equivalent(reference, first), equivalent(reference, second)
        automatic.append({"id": key, "kind": row["kind"], "book": row["book"],
                          "unimernet_correct": first_correct, "paddle_correct": second_correct,
                          "manual_tokens": edit_count("", reference),
                          "unimernet_edits": 0 if first_correct else edit_count(first, reference),
                          "unimernet_seconds": row["first"]["seconds"], "paddle_seconds": row["second"]["seconds"]})

    trials = defaultdict(list)
    seen_sessions = set()
    for path in args.results:
        submission = json.loads(path.read_text())
        if (submission["pilot"] != fingerprint or submission["group"] not in groups
                or not submission["session"] or submission["session"] in seen_sessions):
            raise ValueError(f"Unexpected or duplicate pilot session in {path}")
        seen_sessions.add(submission["session"])
        expected = groups[submission["group"]]
        recorded = submission["trials"]
        if len(recorded) > len(expected):
            raise ValueError(f"Too many trials in {path}")
        for row, task in zip(recorded, expected[:len(recorded)], strict=True):
            key, mode = task["id"], task["mode"]
            if (row["id"] != key or row["mode"] != mode or type(row["active_ms"]) is not int
                    or row["active_ms"] < 0 or not isinstance(row["requested_paddle"], bool)
                    or not isinstance(row["used_paddle"], bool)
                    or (row["requested_paddle"] and mode == "manual")
                    or (row["used_paddle"] and not row["requested_paddle"])):
                raise ValueError(f"Invalid trial for {key} in {path}")
            latex = row["latex"]
            if latex is not None and (not isinstance(latex, str) or not latex.strip() or len(latex) > 65536):
                raise ValueError(f"Invalid LaTeX for {key} in {path}")
            case = cases[key]
            active = row["active_ms"] / 1000
            latency = case["first"]["seconds"] if mode == "assisted" else 0
            if row["requested_paddle"]:
                latency += case["second"]["seconds"]
            trials[mode].append({"id": key, "submitted": latex is not None,
                                 "correct": equivalent(strip_terminal_punctuation(case["reference"]),
                                                       strip_terminal_punctuation(latex or "")),
                                 "active_seconds": active, "total_seconds": active + latency,
                                 "requested_paddle": row["requested_paddle"], "used_paddle": row["used_paddle"]})
    output = {"automatic": {"cases": len(automatic),
                             "unimernet_correct": sum(row["unimernet_correct"] for row in automatic),
                             "paddle_correct": sum(row["paddle_correct"] for row in automatic),
                             "either_correct": sum(row["unimernet_correct"] or row["paddle_correct"] for row in automatic),
                             "manual_tokens": sum(row["manual_tokens"] for row in automatic),
                             "unimernet_edits": sum(row["unimernet_edits"] for row in automatic),
                             "median_unimernet_seconds": median(row["unimernet_seconds"] for row in automatic),
                             "median_paddle_seconds": median(row["paddle_seconds"] for row in automatic)},
              "timed_sessions": len(seen_sessions), "human": summarize(trials), "paired": paired_times(trials),
              "cases": automatic, "trials": dict(trials)}
    write_json(args.output, output)
    print(json.dumps({key: output[key] for key in ("automatic", "timed_sessions", "human", "paired")}, indent=2))


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    launch = commands.add_parser("prepare", help="Build the offline timed pilot page")
    launch.add_argument("--katex", type=Path, required=True)
    evaluate = commands.add_parser("report", help="Score engine output and optional timed submissions")
    evaluate.add_argument("--renderer", type=Path, required=True)
    evaluate.add_argument("--chrome", type=Path)
    evaluate.add_argument("--results", type=Path, nargs="*", default=[])
    for command in (launch, evaluate):
        command.add_argument("dataset", type=Path)
        command.add_argument("unimernet", type=Path)
        command.add_argument("paddle", type=Path)
        command.add_argument("output", type=Path)
    args = parser.parse_args()
    try:
        cases = read_cases(args.dataset, args.unimernet, args.paddle)
        if not cases:
            raise ValueError("The pilot has no crops")
        (prepare if args.command == "prepare" else report)(cases, args)
    except (ValueError, KeyError, TypeError, OSError) as error:
        parser.exit(1, f"formula_pilot: {error}\n")


if __name__ == "__main__":
    main()
