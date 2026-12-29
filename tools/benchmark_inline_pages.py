#!/usr/bin/env python3
"""Evaluate the inline reader on linked scripts and nearby prose in page manifests."""

import argparse
from collections import defaultdict
import json
from pathlib import Path
from tempfile import TemporaryDirectory

from PIL import Image

from benchmark_inline_math import outcomes, predict
from inline_math import Reader, prepare, token


def bounds(refs):
    boxes = [r["box"] for r in refs]
    return (min(b[0] for b in boxes), min(b[1] for b in boxes),
            max(b[2] for b in boxes), max(b[3] for b in boxes))


def samples(refs):
    """Select whole contiguous runs by parent, before looking at predictions."""
    attached = defaultdict(list)
    for i, ref in enumerate(refs):
        if ref["role"] != "base" and ref.get("parent") is not None:
            attached[ref["parent"]].append(i)
    for i, children in attached.items():
        if i < 0 or i >= len(refs) or refs[i]["role"] != "base" or children != list(range(i+1, i+1+len(children))):
            continue
        group = refs[i:children[-1]+1]
        if len({r["role"] for r in group[1:]}) != 1:
            continue
        if not all(r["text"] and len(r["text"]) == 1 and r["text"].isalnum() for r in group):
            continue
        try:
            targets = [token(r["text"], r["role"]) for r in group]
        except ValueError:
            continue  # Outside the reader's alphabet.
        x, y, right, bottom = group[0]["box"]
        left, _, end, _ = bounds(group[1:])
        if left <= x or end <= right or left-right > .5*(bottom-y):
            continue
        yield "multi" if len(group) > 2 else group[1]["role"], targets, bounds(group)

    # These are controls sampled from text-like runs, not manual prose labels.
    count = 0
    for i in range(0, len(refs)-3, 4):
        group = refs[i:i+4]
        if not all(j not in attached and r["role"] == "base" and r["text"] and
                   r["text"].isascii() and r["text"].islower() for j, r in enumerate(group, i)):
            continue
        boxes = [r["box"] for r in group]
        if all(a[0] < b[0] and abs(a[3]-b[3]) < 10 and -4 <= b[0]-a[2] <= 6
               for a, b in zip(boxes, boxes[1:])):
            yield "prose", [], bounds(group[:2])
            count += 1
            if count == 32:
                break


def additional_pages(sources):
    """Use later pages of the same three PDFs, with the original metadata extractor."""
    from prepare_inline_script_holdout import pdf_lines, raster, restrict
    with TemporaryDirectory() as folder:
        image = Path(folder) / "page.png"
        for article, first, last in (("adam", 6, 15), ("attention", 7, 15), ("diffusion", 6, 25)):
            pdf = sources / (article + ".pdf")
            for number in range(first, last+1):
                raster(pdf, number, 300, image)
                with Image.open(image) as scan:
                    lines = pdf_lines(pdf, number, scan.convert("L"))
                refs, _ = restrict([], lines)
                yield {"article": article, "page": number, "references": refs, "image": image,
                       "coverage": "PDF text metadata"}


def evaluate(reader, pages, root=Path(".")):
    results = {}
    for page in pages:
        article = results.setdefault(page["article"], {
            "coverage": page.get("coverage"), "pages": 0, "sampled_pages": 0,
            "categories": {}, "unreadable": 0})
        article["pages"] += 1
        rows, kinds = [], []
        with Image.open(root / page["image"]) as image:
            for kind, labels, box in samples(page["references"]):
                try:
                    pixels = prepare(image.crop(box))
                except ValueError:
                    article["unreadable"] += 1
                    continue
                rows.append((pixels, labels))
                kinds.append(kind)
        if rows:
            article["sampled_pages"] += 1
        for kind, correct in zip(kinds, outcomes(rows, predict(reader, rows)), strict=True):
            scores = article["categories"].setdefault(kind, {"count": 0, "correct": 0})
            scores["count"] += 1
            scores["correct"] += correct
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("model", type=Path)
    inputs = parser.add_mutually_exclusive_group(required=True)
    inputs.add_argument("--manifest", type=Path, help="page JSON from prepare_inline_script_holdout.py")
    inputs.add_argument("--more-pdfs", type=Path, help="directory with adam.pdf, attention.pdf and diffusion.pdf")
    args = parser.parse_args()
    reader = Reader(args.model)
    if args.manifest:
        results = evaluate(reader, json.loads(args.manifest.read_text()), args.manifest.parent)
    else:
        results = evaluate(reader, additional_pages(args.more_pdfs))
    print(json.dumps(results, indent=2))


if __name__ == "__main__":
    main()
