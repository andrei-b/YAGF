#!/usr/bin/env python3
"""Compare formula readers on identical, verified equation crops."""
import argparse
from collections import defaultdict
from concurrent.futures import ThreadPoolExecutor
from contextlib import redirect_stdout
import hashlib
import json
from math import ceil
from pathlib import Path
import re
from statistics import median
import sys
import time
from urllib.parse import urlparse

from benchmark_old_scans_math import official_renderer, rendered_successfully, write_json
from formula_tool import add_reader_options, page_image, read_formula, reader_for


def categories(latex):
    result = []
    if re.search(r"\\(?:[dtc]?frac|[dt]?binom)(?![a-zA-Z])", latex):
        result.append("fractions")
    if re.search(r"(?<!\\)[_^]", latex):
        result.append("scripts")
    if re.search(r"\\\\|\\begin\s*\{\s*(?:align\w*|array|cases|\w*matrix|gather\w*|split)\*?\s*\}", latex):
        result.append("multiline")
    return result or ["other"]


def source_book(rule):
    if rule.get('book'):
        return rule['book']
    parts = urlparse(rule.get('url', '')).path.strip('/').split('/')
    return parts[1] if len(parts) >= 2 and parts[0] == 'details' else ''


def load_crops(directories, heldout_book):
    samples, paths = {}, {}
    for directory in directories:
        for line in (directory / "rules.jsonl").read_text().splitlines():
            if not line.strip():
                continue
            rule = json.loads(line)
            key = rule["id"]
            if (key in samples or Path(key).name != key or key in {"", ".", ".."}
                    or rule["type"] != "math" or not rule["math"].strip()):
                raise ValueError(f"Invalid or duplicate crop rule {key!r}")
            image = directory / "images" / f"{key}.png"
            book = source_book(rule)
            if not book:
                raise ValueError(f"Crop {key} needs a source book or an Internet Archive details URL")
            with image.open("rb") as stream:
                checksum = hashlib.file_digest(stream, "sha256").hexdigest()
            samples[key] = {"book": book, "split": "heldout" if book == heldout_book else "development",
                            "reference": rule["math"], "image_sha256": checksum,
                            "categories": categories(rule["math"])}
            paths[key] = image
    if not any(case['split'] == 'heldout' for case in samples.values()):
        raise ValueError('Supply verified crops from the named held-out book')
    heldout_hashes = {case["image_sha256"] for case in samples.values() if case["split"] == "heldout"}
    if any(case["image_sha256"] in heldout_hashes for case in samples.values()
           if case["split"] == "development"):
        raise ValueError("The same crop image is present in development and held-out books")
    # Run the held-out book in a contiguous group for predictable batch progress.
    order = sorted(samples, key=lambda key: (samples[key]["split"] != "heldout", samples[key]["book"], key))
    return {key: samples[key] for key in order}, paths


def predict(args):
    samples, paths = load_crops(args.dataset, args.heldout_book)
    config = vars(args).copy()
    setting_keys = {
        "paddle": ("threads", "paddle_model"),
        "unimernet": ("threads", "unimernet_source", "unimernet_weights", "crop_timeout", "max_tokens"),
        "granite": ("granite_url",),
    }[args.engine]
    run = {"engine": args.engine, "label": args.label or args.engine,
           "settings": {key: config[key] for key in setting_keys},
           "heldout_book": args.heldout_book, "samples": samples, "predictions": {}}
    if args.output.exists():
        if not args.resume:
            raise ValueError("Output exists. Use --resume or choose a new output file")
        previous = json.loads(args.output.read_text())
        if (previous.get("label", previous["engine"]) != run["label"] or
                any(previous[key] != run[key] for key in ("engine", "settings", "heldout_book", "samples"))):
            raise ValueError("The saved benchmark settings or crop data differ")
        run = previous
    pending = [key for key in samples if key not in run["predictions"]]
    if not pending:
        return
    start = time.monotonic()
    with redirect_stdout(sys.stderr):
        reader = reader_for(args)
    if "model" in run and run["model"] != reader.model:
        raise ValueError("The served model differs from the saved benchmark run")
    run["model"] = reader.model
    run["model_load_seconds"] = round(time.monotonic() - start, 3)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    for key in pending:
        image = page_image(paths[key], 1, 300)
        start = time.monotonic()
        with redirect_stdout(sys.stderr):
            try:
                row = {"latex": read_formula(reader, image)}
            except (RuntimeError, ValueError, OSError) as error:
                row = {"error": str(error) or type(error).__name__}
        row["seconds"] = round(time.monotonic() - start, 3)
        run["predictions"][key] = row
        write_json(args.output, run)
        print(f"{len(run['predictions'])}/{len(samples)} {key} {row['seconds']:.2f}s", file=sys.stderr, flush=True)


def measures(keys, outcomes, predictions):
    times = sorted(predictions[key]["seconds"] for key in keys)
    return {"correct": sum(outcomes[key] for key in keys), "scored": len(keys),
            "missing_readings": sum("latex" not in predictions[key] for key in keys),
            "median_seconds": round(median(times), 3) if times else None,
            "p90_seconds": times[ceil(.9 * len(times)) - 1] if times else None}


def strip_terminal_punctuation(latex):
    # A dot following \right is an invisible delimiter in LaTeX.
    return re.sub(r"(\\right\s*\.)\s*$|(?<!\\)[.,;]\s*$", r"\1", latex).rstrip()


def script_scores(keys, samples, predictions, parsed):
    from benchmark_formula_symbols import edits
    totals = {kind: {'reference': 0, 'edits': 0} for kind in ('sub', 'sup')}
    covered = 0
    for key in keys:
        reference = parsed.get(samples[key]['reference'])
        if reference is None:
            continue
        covered += 1
        prediction = parsed.get(predictions[key].get('latex', ''))
        for kind in totals:
            wanted = [script[1:] for script in reference['scripts'] if script[0] == kind]
            actual = [script[1:] for script in prediction['scripts'] if script[0] == kind] if prediction else []
            totals[kind]['reference'] += len(wanted)
            totals[kind]['edits'] += edits(wanted, actual)
    return {'formulas': covered, 'subscripts': totals['sub'], 'superscripts': totals['sup']}


def score(args):
    runs = [json.loads(path.read_text()) for path in args.predictions]
    names = [run.get("label", run["engine"]) for run in runs]
    if len(set(names)) != len(names):
        raise ValueError("Give each prediction run a distinct label")
    baseline = args.baseline or names[0]
    if baseline not in names:
        raise ValueError('Baseline must be one of the prediction run labels')
    samples = runs[0]["samples"]
    heldout = runs[0]["heldout_book"]
    if any(run["samples"] != samples or run["heldout_book"] != heldout or
           run["predictions"].keys() != samples.keys() for run in runs):
        raise ValueError("All prediction runs must cover the same complete crop set and split")
    args.output.parent.mkdir(parents=True, exist_ok=True)
    renderer = official_renderer(args.renderer, args.output.parent, args.chrome)

    def scoring_latex(text):
        if text is not None and args.ignore_terminal_punctuation:
            return strip_terminal_punctuation(text)
        return text

    expressions = {scoring_latex(sample["reference"]) for sample in samples.values()}
    for run in runs:
        expressions.update(scoring_latex(row["latex"]) for row in run["predictions"].values() if "latex" in row)
    expressions = sorted(expressions)
    with ThreadPoolExecutor(max_workers=args.render_workers) as pool:
        rendered = dict(zip(expressions, pool.map(renderer.render_equation, expressions), strict=True))
    outcomes, excluded = {}, []
    groups = defaultdict(list)
    for key, sample in samples.items():
        source = scoring_latex(sample["reference"])
        reference = rendered[source]
        if not rendered_successfully(reference):
            excluded.append(key)
            continue
        groups["all"].append(key)
        groups[sample["split"]].append(key)
        groups["book: " + sample["book"]].append(key)
        for category in sample["categories"]:
            groups["category: " + category].append(key)
            groups[sample["split"] + " / " + category].append(key)
        outcomes[key] = {}
        for name, run in zip(names, runs, strict=True):
            text = scoring_latex(run["predictions"][key].get("latex"))
            prediction = rendered.get(text)
            outcomes[key][name] = text == source or (
                rendered_successfully(prediction) and
                renderer.compare_rendered_equations(reference, prediction) and
                renderer.compare_rendered_equations(prediction, reference))
    if not outcomes:
        raise ValueError("No reference formula rendered successfully")
    parsed = None
    if args.katex:
        from benchmark_formula_symbols import parse_formulas
        formulas = [sample['reference'] for sample in samples.values()]
        formulas.extend(row.get('latex', '') for run in runs for row in run['predictions'].values())
        parsed = parse_formulas(formulas, args.katex)
    summary = {}
    for name, run in zip(names, runs, strict=True):
        passes = {key: results[name] for key, results in outcomes.items()}
        summary[name] = {group: measures(keys, passes, run["predictions"]) for group, keys in groups.items()}
        for group, keys in groups.items():
            metrics = summary[name][group]
            metrics['fixes'] = sum(passes[key] and not outcomes[key][baseline] for key in keys)
            metrics['regressions'] = sum(not passes[key] and outcomes[key][baseline] for key in keys)
            if run.get('study'):
                reviews = [run['predictions'][key].get('ai_review', {}) for key in keys]
                metrics['ai_decisions'] = sum('candidate' in review for review in reviews)
                metrics['ai_abstentions'] = sum(review.get('status') == 'unresolved' for review in reviews)
                metrics['ai_errors'] = sum('error' in review for review in reviews)
            if parsed is not None:
                metrics['scripts'] = script_scores(keys, samples, run['predictions'], parsed)
    write_json(args.output, {"heldout_book": heldout, 'baseline': baseline,
                            "ignore_terminal_punctuation": args.ignore_terminal_punctuation, "summary": summary,
                            "outcomes": outcomes, "unrenderable_references": excluded})
    for name in names:
        print(f"{name}: {json.dumps({group: summary[name][group] for group in ('all', 'development', 'heldout') if group in groups})}")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    reader = commands.add_parser("predict")
    reader.add_argument("output", type=Path)
    reader.add_argument("--dataset", type=Path, action="append", required=True,
                        help="Directory with rules.jsonl and images/<id>.png (repeatable)")
    reader.add_argument("--heldout-book", required=True)
    reader.add_argument("--label", help="Name this run when comparing multiple checkpoints of one engine")
    reader.add_argument("--resume", action="store_true")
    add_reader_options(reader)
    scorer = commands.add_parser("score")
    scorer.add_argument("output", type=Path)
    scorer.add_argument("predictions", type=Path, nargs="+")
    scorer.add_argument("--renderer", required=True, type=Path, help="Archived olmOCR KaTeX render.py")
    scorer.add_argument("--chrome", type=Path)
    scorer.add_argument('--baseline', help='Label to use when counting fixes and regressions (default: first run)')
    scorer.add_argument('--katex', type=Path, help='KaTeX bundle for subscript and superscript edit counts')
    scorer.add_argument("--render-workers", type=int, default=2)
    scorer.add_argument("--ignore-terminal-punctuation", action="store_true",
                        help="Diagnostic score after ignoring one final comma, period or semicolon")
    args = parser.parse_args()
    if args.command == "predict" and min(args.threads, args.max_tokens, args.crop_timeout) <= 0:
        parser.error("Thread count and decoder limits must be positive")
    try:
        (predict if args.command == "predict" else score)(args)
    except (ValueError, RuntimeError, ImportError, OSError) as error:
        parser.exit(1, f"benchmark_formula_crops: {error}\n")


if __name__ == "__main__":
    main()
