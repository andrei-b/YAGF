#!/usr/bin/env python3
"""Extract inline crops from YAGF history and build a local, reviewed FastIMR profile."""

import argparse
import base64
import hashlib
from io import BytesIO
import json
from pathlib import Path
import re

from PIL import Image


def crops(project):
    """Deduplicate repeated requests without mixing page images or OCR roles."""
    seen = set()
    for page in project["document"]["pages"]:
        history = page.get("recognition_history", {})
        for run in history.get("runs", []):
            if (run["engine"] != "fastimr" or "(inline)" not in run.get("model", "")
                    or run["role"] != "primary"):
                continue
            source, key = run["source_sha256"], run["input_sha256"]
            if not re.fullmatch("[0-9a-f]{64}", source):
                raise ValueError("Missing source fingerprint")
            data = base64.b64decode(history["inputs"][key], validate=True)
            if hashlib.sha256(data).hexdigest() != key:
                raise ValueError("Saved page checksum mismatch")
            with Image.open(BytesIO(data)) as scan:
                for x, y, w, h in run["output"]["requested_crops"]:
                    if not (0 <= x < x+w <= scan.width and 0 <= y < y+h <= scan.height):
                        raise ValueError("Invalid history crop")
                    name = f"{page['number']}-{key}-{x}-{y}-{w}-{h}.png"
                    if name in seen:
                        continue
                    seen.add(name)
                    image = scan.crop((x, y, x+w, y+h)).convert("L")
                    yield source, page["number"], name, image


def extract(project, directory):
    directory.mkdir(parents=True, exist_ok=True)
    manifest = directory / "review.json"
    if manifest.exists():
        raise FileExistsError(f"Will not overwrite {manifest}")
    rows = []
    for source, page, name, image in crops(project):
        image.save(directory / name)
        rows.append(dict(source_sha256=source, page=page, image=name, latex=""))
    if not rows:
        raise ValueError("No inline FastIMR requests found")
    manifest.write_text(json.dumps(rows, indent=2), encoding="utf-8")
    print(f"Extracted {len(rows)} crops. Enter verified LaTeX in {manifest} and leave others blank.")


def build(project, directory):
    from fastimr import BookReader

    review = json.loads((directory / "review.json").read_text(encoding="utf-8"))
    labels = {(r["source_sha256"], r["page"], r["image"]): r["latex"].strip()
              for r in review if r["latex"].strip()}
    examples, records, sources = [], [], set()
    # Read the original ink, even if an exported PNG has since been edited.
    for source, page, name, image in crops(project):
        latex = labels.pop((source, page, name), None)
        if latex:
            sources.add(source)
            examples.append((image, latex))
            records.append(dict(page=page, size=image.size, latex=latex,
                                gray=base64.b64encode(image.tobytes()).decode("ascii")))
    if labels or len(sources) != 1:
        raise ValueError("Select verified examples from exactly one source in this project")
    source = sources.pop()
    reader = BookReader(examples)  # Check alignment before saving a profile.
    folder = directory / "profiles"
    folder.mkdir(exist_ok=True)
    path = folder / (source + ".json")
    payload = json.dumps(dict(version=1, source_sha256=source, examples=records))
    if len(payload) > 8 * 1024 * 1024:
        raise ValueError("Book profile is too large")
    path.write_text(payload, encoding="utf-8")
    print(f"{len(records)} examples, {len(reader.samples)} glyphs, {len(reader.labels)} classes in {path}")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=["extract", "build"])
    parser.add_argument("project", type=Path)
    parser.add_argument("directory", type=Path)
    args = parser.parse_args()
    action = extract if args.command == "extract" else build
    action(json.loads(args.project.read_text(encoding="utf-8")), args.directory)
