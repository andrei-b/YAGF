"""Read YAGF formula crops with FastIMR and a local-only Rapid LaTeX fallback."""

import argparse
from importlib.metadata import PackageNotFoundError, version
import json
from pathlib import Path
import re
import sys
import time

from PIL import Image, ImageOps


def readers_for(reader, inline, spelling=False):
    """Keep the book-aware script pass independent of spelling proposals."""
    try:
        expressions = reader(mode="expression")
    except ValueError:
        # FastIMR 0.5.0 has neither the expression nor the script mode.
        expressions = None
    if not inline:
        readers = {mode: reader(mode=mode) for mode in ("multiline", "display")}
        if expressions:
            readers["expression"] = expressions
        readers.update({mode: reader(mode=mode) for mode in ("scientific", "line")})
        return readers
    readers = ({"expression": expressions} if expressions else
               {"scientific": reader(mode="scientific")})
    if not spelling:
        readers["inline"] = reader(mode="script" if expressions else "inline")
    return readers


PAIR = re.compile(r"(?:[a-zA-Z0-9]|\\[a-zA-Z]+)\s*[_^]\{(?:[a-zA-Z0-9]|\\[a-zA-Z]+)\}[.,]?")
# The older line readers can silently flatten notation outside their vocabulary.
EXTENDED = re.compile(r"\\mathbb\{|_\{\\mathcal\{|\\sim\b|[/:;]|[_^]\{\\(?:infty|ast)\}|\\\w*arrow\b")


def trusted_script(reading, crop):
    # A math score describes the crop, not the correctness of its transcription.
    # A short-script network can read an entire arrow as a minus sign.
    if crop.width > 3 * crop.height or reading.math_score < .90:
        return False
    text = reading.latex
    if PAIR.fullmatch(text):
        return reading.confidence >= .70
    return (crop.width <= 1.8 * crop.height and reading.confidence >= .90
            and text.count("(") == text.count(")") and text.count("[") == text.count("]"))


def fallback(path, boxes, entries, pending, deadline):
    """Retry only unresolved ink. No remote service or invented confidence."""
    if not pending or time.monotonic() >= deadline:
        return
    try:
        from math_ocr import recognize as rapid
    except ImportError:
        return  # A standalone FastIMR environment may lack Rapid LaTeX.
    try:
        readings = rapid(path, [boxes[i] for i in pending],
                         time_budget=deadline-time.monotonic(), crop_timeout=8)
    except Exception as error:
        print(f"Rapid LaTeX unavailable: {error}", file=sys.stderr)
        return
    for i, reading in zip(pending, readings, strict=True):
        if reading.get("text"):
            entries[i].update(text=reading["text"], mode="rapid-latex-ocr")
        elif reading.get("error"):
            entries[i]["error"] = reading["error"]


def recognize(readers, image, boxes, deadline, retry_path=None):
    results = []
    for start in range(0, len(boxes), 32):
        batch = boxes[start:start + 32]
        entries = [{"box": [x, y, right-x, bottom-y]} for x, y, right, bottom in batch]
        crops = {}
        originals = {}
        for i, box in enumerate(batch):
            if time.monotonic() >= deadline:
                break
            crop = image.crop(box).convert("L")
            bounds = ImageOps.invert(crop).point(lambda v: 255 if v > 65 else 0).getbbox()
            if bounds:
                crops[i] = crop.crop(bounds)
                originals[i] = crop
        pending = list(crops)
        alternatives = {}
        for mode, reader in readers.items():
            if not pending or time.monotonic() >= deadline:
                break
            # The expression reader adjusts contrast before locating ink.
            # Trimming first can lose the faint edge of a small Greek letter.
            inputs = originals if mode == "expression" else crops
            readings = reader.recognize_many(inputs[i] for i in pending)
            retry = []
            for i, reading in zip(pending, readings, strict=True):
                # Old line logits can give very high scores to flattened,
                # out-of-vocabulary notation. Prefer a general model there.
                wide = crops[i].width > 7*crops[i].height
                if (mode == "expression" and "line" in readers and reading is not None
                        and not EXTENDED.search(reading.latex)):
                    # Preserve the specialist readers for ordinary equations.
                    alternatives[i] = reading
                    retry.append(i)
                elif (reading is None
                        or (mode == "inline" and not trusted_script(reading, crops[i]))
                        or (mode == "line" and wide and reading.confidence < .98)
                        or (retry_path and mode == "scientific" and reading.confidence < .85)):
                    retry.append(i)
                else:
                    entries[i].update(text=reading.latex, confidence=reading.confidence, mode=mode)
            pending = retry
        for i in pending:
            if i in alternatives:
                reading = alternatives[i]
                entries[i].update(text=reading.latex, confidence=reading.confidence, mode="expression")
        pending = [i for i in pending if i not in alternatives]
        if retry_path:
            fallback(retry_path, batch, entries, pending, deadline)
        for entry in entries:
            if "text" not in entry and "error" not in entry:
                entry["error"] = ("Formula time budget exhausted" if time.monotonic() >= deadline
                                  else "FastIMR could not read this equation crop.")
        results.extend(entries)
        progress = {"done": len(results), "total": len(boxes)}
        print("YAGF_PROGRESS", json.dumps(progress), file=sys.stderr, flush=True)
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("boxes", nargs="?", type=Path)
    parser.add_argument("--time-budget", type=float, required=True)
    parser.add_argument("--inline", action="store_true")
    parser.add_argument("--spelling", action="store_true")
    parser.add_argument("--local-fallback", action="store_true")
    args = parser.parse_args()
    deadline = time.monotonic() + args.time_budget
    try:
        from fastimr import Reader
        readers = readers_for(Reader, args.inline, args.spelling)
    except (ImportError, TypeError, ValueError) as error:
        sys.exit(f"Install FastIMR 0.5.1 in the selected Python environment ({error}).")
    try:
        installed = version("fastimr")
    except PackageNotFoundError:
        pass  # Source checkouts can run without installed distribution metadata.
    else:
        print("YAGF_PROGRESS", json.dumps({"model_version": installed}), file=sys.stderr, flush=True)
    with Image.open(args.image) as image:
        boxes = json.loads(args.boxes.read_text()) if args.boxes else [[0, 0, *image.size]]
        for x, y, right, bottom in boxes:
            if not (0 <= x < right <= image.width and 0 <= y < bottom <= image.height):
                sys.exit("Invalid FastIMR equation crop.")
        retry_path = args.image if args.local_fallback and not args.spelling else None
        print(json.dumps(recognize(readers, image, boxes, deadline, retry_path), allow_nan=False))


if __name__ == "__main__":
    main()
