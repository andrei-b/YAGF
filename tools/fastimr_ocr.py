"""Read YAGF formula crops with FastIMR and a local-only Rapid LaTeX fallback."""

import argparse
import json
from pathlib import Path
import sys
import time

from PIL import Image, ImageOps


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
        for i, box in enumerate(batch):
            if time.monotonic() >= deadline:
                break
            crop = image.crop(box).convert("L")
            bounds = ImageOps.invert(crop).point(lambda v: 255 if v > 65 else 0).getbbox()
            if bounds:
                crops[i] = crop.crop(bounds)
        pending = list(crops)
        for mode, reader in readers.items():
            if not pending or time.monotonic() >= deadline:
                break
            readings = reader.recognize_many(crops[i] for i in pending)
            retry = []
            for i, reading in zip(pending, readings, strict=True):
                # Old line logits can give very high scores to flattened,
                # out-of-vocabulary notation. Prefer a general model there.
                wide = crops[i].width > 7*crops[i].height
                if (reading is None
                        or (mode == "line" and wide and reading.confidence < .98)
                        or (retry_path and mode == "scientific" and reading.confidence < .85)):
                    retry.append(i)
                else:
                    entries[i].update(text=reading.latex, confidence=reading.confidence, mode=mode)
            pending = retry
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
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--inline", action="store_true")
    mode.add_argument("--local-fallback", action="store_true")
    args = parser.parse_args()
    deadline = time.monotonic() + args.time_budget
    try:
        from fastimr import Reader
        modes = ("inline",) if args.inline else ("multiline", "display", "scientific", "line")
        readers = {mode: Reader(mode=mode) for mode in modes}
    except (ImportError, TypeError, ValueError) as error:
        sys.exit(f"Install FastIMR 0.5 in the selected Python environment ({error}).")
    with Image.open(args.image) as image:
        boxes = json.loads(args.boxes.read_text()) if args.boxes else [[0, 0, *image.size]]
        for x, y, right, bottom in boxes:
            if not (0 <= x < right <= image.width and 0 <= y < bottom <= image.height):
                sys.exit("Invalid FastIMR equation crop.")
        retry_path = args.image if args.local_fallback else None
        print(json.dumps(recognize(readers, image, boxes, deadline, retry_path), allow_nan=False))


if __name__ == "__main__":
    main()
