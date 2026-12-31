#!/usr/bin/env python3
"""Build a local FastIMR profile from reviewed YAGF history or DjVu regions."""

import argparse
import base64
import hashlib
from io import BytesIO
import json
from pathlib import Path
import re
import subprocess
from tempfile import NamedTemporaryFile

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


def _save(directory, source, reviewed):
    from fastimr import BookReader

    examples, records = [], []
    for page, image, latex in reviewed:
        if not (10 <= image.height <= 180 and 6 <= image.width <= 10*image.height):
            raise ValueError(f"Invalid reference size on page {page}")
        examples.append((image, latex))
        records.append(dict(page=page, size=image.size, latex=latex,
                            gray=base64.b64encode(image.tobytes()).decode("ascii")))
    reader = BookReader(examples)  # Check alignment before saving a profile.
    folder = directory / "profiles"
    folder.mkdir(exist_ok=True)
    path = folder / (source + ".json")
    payload = json.dumps(dict(version=1, source_sha256=source, examples=records))
    if len(payload) > 8 * 1024 * 1024:
        raise ValueError("Book profile is too large")
    out = NamedTemporaryFile("w", dir=folder, encoding="utf-8", delete=False)
    temporary = Path(out.name)
    try:
        with out:
            out.write(payload)
        temporary.replace(path)
    finally:
        temporary.unlink(missing_ok=True)
    print(f"{len(records)} examples, {len(reader.samples)} glyphs, {len(reader.labels)} classes in {path}")


def build(project, directory):
    review = json.loads((directory / "review.json").read_text(encoding="utf-8"))
    labels = {(r["source_sha256"], r["page"], r["image"]): r["latex"].strip()
              for r in review if r["latex"].strip()}
    reviewed, sources = [], set()
    # Read the original ink, even if an exported PNG has since been edited.
    for source, page, name, image in crops(project):
        latex = labels.pop((source, page, name), None)
        if latex:
            sources.add(source)
            reviewed.append((page, image, latex))
    if labels or len(sources) != 1:
        raise ValueError("Select verified examples from exactly one source in this project")
    _save(directory, sources.pop(), reviewed)


def _page(path, number):
    command = ["ddjvu", "-format=pnm", f"-page={number}", str(path.resolve())]
    data = subprocess.check_output(command, timeout=45)
    with Image.open(BytesIO(data)) as scan:
        return scan.convert("L")


def build_djvu(path, directory):
    """Fit from native-resolution regions, even if the project saved only one page."""
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    source = digest.hexdigest()
    review = json.loads((directory / "review.json").read_text(encoding="utf-8"))
    if review["source_sha256"] != source:
        raise ValueError("The reviewed regions belong to a different source")
    pages = {}
    for item in review["examples"]:
        latex = item["latex"].strip()
        if not latex:
            continue
        page, box = item["page"], item["box"]
        if (type(page) is not int or page < 1 or not isinstance(box, list) or len(box) != 4
                or any(type(v) is not int for v in box)):
            raise ValueError("Expected a positive page number and an integer x, y, width, height")
        regions = pages.setdefault(page, {})
        if tuple(box) in regions:
            raise ValueError(f"Duplicate reference on page {page}")
        regions[tuple(box)] = latex
    if not pages:
        raise ValueError("No reviewed DjVu regions")
    reviewed = []
    for page, regions in pages.items():
        scan = _page(path, page)
        for (x, y, w, h), latex in regions.items():
            if not (0 <= x < x+w <= scan.width and 0 <= y < y+h <= scan.height):
                raise ValueError(f"Invalid native DjVu region on page {page}")
            reviewed.append((page, scan.crop((x, y, x+w, y+h)), latex))
    _save(directory, source, reviewed)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("command", choices=["extract", "build", "build-djvu"])
    parser.add_argument("source", type=Path, help="YAGF project or original DjVu for build-djvu")
    parser.add_argument("directory", type=Path)
    args = parser.parse_args()
    if args.command == "build-djvu":
        build_djvu(args.source, args.directory)
    else:
        action = extract if args.command == "extract" else build
        action(json.loads(args.source.read_text(encoding="utf-8")), args.directory)
