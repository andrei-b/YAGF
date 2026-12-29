"""Read one single-line equation per YAGF crop with the local FastIMR package."""

import argparse
import json
from pathlib import Path
import sys
import time

from PIL import Image


def recognize(reader, image, boxes, deadline):
    results = []
    for start in range(0, len(boxes), 32):
        batch = boxes[start:start + 32]
        if time.monotonic() >= deadline:
            readings = None
        else:
            readings = reader.recognize_many(image.crop(box) for box in batch)
        for i, (x, y, right, bottom) in enumerate(batch):
            entry = {"box": [x, y, right - x, bottom - y]}
            if readings is None:
                entry["error"] = "Formula time budget exhausted"
            elif readings[i] is None:
                entry["error"] = "FastIMR could not read this crop as a single-line equation."
            else:
                entry.update(text=readings[i].latex, confidence=readings[i].confidence)
            results.append(entry)
        progress = {"done": len(results), "total": len(boxes)}
        print("YAGF_PROGRESS", json.dumps(progress), file=sys.stderr, flush=True)
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("boxes", nargs="?", type=Path)
    parser.add_argument("--time-budget", type=float, required=True)
    args = parser.parse_args()
    deadline = time.monotonic() + args.time_budget
    try:
        from fastimr import Reader
        reader = Reader(mode="line")
    except (ImportError, TypeError) as error:
        sys.exit(f"Install FastIMR 0.2 in the selected Python environment ({error}).")
    with Image.open(args.image) as image:
        boxes = json.loads(args.boxes.read_text()) if args.boxes else [[0, 0, *image.size]]
        for x, y, right, bottom in boxes:
            if not (0 <= x < right <= image.width and 0 <= y < bottom <= image.height):
                sys.exit("Invalid FastIMR equation crop.")
        print(json.dumps(recognize(reader, image, boxes, deadline), allow_nan=False))


if __name__ == "__main__":
    main()
