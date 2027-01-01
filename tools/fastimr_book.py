#!/usr/bin/env python3
"""Build or inspect a local FastIMR profile from reviewed YAGF history, DjVu or image pages."""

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


def _print_proportions(proportions):
    """Distinguish the share of reviewed symbols from their relative size."""
    for role in ("normal", "subscript", "superscript"):
        data = proportions.get(role, {})
        if "glyph_count" not in data or "glyph_fraction" not in data:
            continue
        line = f"  {role.capitalize()}  {data['glyph_count']} symbols ({data['glyph_fraction']:.1%})"
        if "script_scale" in data:
            line += f", estimated size {data['script_scale']:.1%} of normal"
        print(line)


def _print_fit(fit):
    layers = " and ".join(name for name in ("input", "output") if fit[name]) or "none"
    print(f"  Per-book layers  {layers} ({fit['glyph_count']} distinct glyphs, "
          f"{fit['class_count']} classes)")


def _save(directory, source, reviewed, *, images=None):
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
    if images is None:
        path = folder / (source + ".json")
        data = dict(version=1, source_sha256=source, page_basis="source")
    else:
        path = folder / ("images-" + source + ".json")
        data = dict(version=2, images=images)
    data["examples"] = records
    # This summary is for inspection. The loader always estimates the active
    # profile again after excluding the page being recognized.
    if getattr(reader, "proportions", None):
        data["proportions"] = reader.proportions
    if getattr(reader, "adaptation", None):
        data["adaptation"] = reader.adaptation
    payload = json.dumps(data, allow_nan=False)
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
    _print_proportions(data.get("proportions", {}))
    if "adaptation" in data:
        _print_fit(data["adaptation"])


def build(project, directory):
    review = json.loads((directory / "review.json").read_text(encoding="utf-8"))
    labels = {(r["source_sha256"], r["page"], r["image"]): r["latex"].strip()
              for r in review if r["latex"].strip()}
    reviewed, sources = [], set()
    pages = project["document"].get("page_sources")
    # Read the original ink, even if an exported PNG has since been edited.
    for source, page, name, image in crops(project):
        latex = labels.pop((source, page, name), None)
        if latex:
            sources.add(source)
            # Keep review filenames in project order. Store each label
            # against the page in its original volume, even after a merge.
            if pages is not None:
                if type(page) is not int or not 1 <= page <= len(pages):
                    raise ValueError("Invalid project page")
                page = pages[page-1]["page"]
                if type(page) is not int or page < 1:
                    raise ValueError("Invalid source page")
            reviewed.append((page, image, latex))
    if labels or len(sources) != 1:
        raise ValueError("Select verified examples from exactly one source in this project")
    _save(directory, sources.pop(), reviewed)


def _page(path, number):
    command = ["ddjvu", "-format=pnm", f"-page={number}", str(path.resolve())]
    data = subprocess.check_output(command, timeout=45)
    with Image.open(BytesIO(data)) as scan:
        return scan.convert("L")


def _digest(path):
    digest = hashlib.sha256()
    with path.open("rb") as stream:
        for chunk in iter(lambda: stream.read(1024 * 1024), b""):
            digest.update(chunk)
    return digest.hexdigest()


def inspect_profile(source, directory, page):
    """Report the reader that would be fitted, excluding this page's examples."""
    from fastimr_ocr import load_book

    if page < 1:
        raise ValueError("Page numbers start at 1")
    if not source.is_file() or not directory.is_dir():
        raise ValueError("Expected an original source file and the directory containing profile JSON files")
    reader = load_book(directory, _digest(source), page)
    if reader is None:
        print("No usable profile for this page. YAGF will use the shared reader.")
        return False
    print(f"Book profile active for {source.name} after excluding the selected page.")
    _print_proportions(getattr(reader, "proportions", {}))
    if fit := getattr(reader, "adaptation", None):
        _print_fit(fit)
    else:
        print("  The installed FastIMR reader does not report fitted layers.")
    return True


def _regions(examples, render):
    pages = {}
    for item in examples:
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
        raise ValueError("No reviewed regions")
    reviewed = []
    for page, regions in pages.items():
        scan = render(page)
        for (x, y, w, h), latex in regions.items():
            if not (0 <= x < x+w <= scan.width and 0 <= y < y+h <= scan.height):
                raise ValueError(f"Invalid native region on page {page}")
            reviewed.append((page, scan.crop((x, y, x+w, y+h)), latex))
    return reviewed


def build_djvu(path, directory):
    """Fit from native-resolution regions, even if the project saved only one page."""
    source = _digest(path)
    review = json.loads((directory / "review.json").read_text(encoding="utf-8"))
    if review["source_sha256"] != source:
        raise ValueError("The reviewed regions belong to a different source")
    reviewed = _regions(review["examples"], lambda n: _page(path, n))
    _save(directory, source, reviewed)


def _image_files(path):
    extensions = {".jp2", ".j2k", ".jpf", ".jpx", ".png", ".jpg", ".jpeg", ".bmp", ".tif", ".tiff"}
    return {p.name: p for p in sorted(path.iterdir())
            if p.suffix.lower() in extensions and not p.is_symlink() and p.is_file()}


def index_images(path, directory):
    """Record original file identities without decoding every scan in a volume."""
    directory.mkdir(parents=True, exist_ok=True)
    manifest = directory / "review.json"
    files = _image_files(path)
    if not files:
        raise ValueError("No image pages found")
    images = {name: _digest(file) for name, file in files.items()}
    with manifest.open("x", encoding="utf-8") as out:
        json.dump(dict(images=images, examples=[]), out, ensure_ascii=False, indent=2)
    print(f"Indexed {len(images)} images. Enter reviewed image, box and latex examples in {manifest}.")


def build_images(path, directory):
    """Share one profile across single-image files, independent of opening order."""
    review = json.loads((directory / "review.json").read_text(encoding="utf-8"))
    files = _image_files(path)
    images = review["images"]
    if not isinstance(images, dict) or not images:
        raise ValueError("Missing image inventory")
    for name, digest in images.items():
        if name not in files or _digest(files[name]) != digest:
            raise ValueError(f"Missing or changed image: {name}")
    # Identical pages must always be excluded together, even under new names.
    sources = sorted(set(images.values()))
    numbers = {digest: i for i, digest in enumerate(sources, 1)}
    by_page = {numbers[digest]: files[name] for name, digest in images.items()}
    examples = []
    for item in review["examples"]:
        name = item["image"]
        if name not in images:
            raise ValueError(f"Unindexed image: {name}")
        examples.append(dict(item, page=numbers[images[name]]))

    def render(page):
        with Image.open(by_page[page]) as scan:
            if getattr(scan, "n_frames", 1) != 1:
                raise ValueError("Expected one page per image")
            return scan.convert("L")

    reviewed = _regions(examples, render)
    source = hashlib.sha256("".join(sources).encode("ascii")).hexdigest()
    _save(directory, source, reviewed, images=sources)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    native = {"build-djvu": build_djvu, "index-images": index_images, "build-images": build_images}
    parser.add_argument("command", choices=["extract", "build", *native, "inspect"])
    parser.add_argument("source", type=Path, help="Project, original document, image directory or individual page")
    parser.add_argument("directory", type=Path, help="Working directory, or the profile directory for inspect")
    parser.add_argument("--page", type=int, help="Source page to exclude for inspect (default 1, automatic for indexed images)")
    args = parser.parse_args()
    if args.command == "inspect":
        try:
            active = inspect_profile(args.source, args.directory, 1 if args.page is None else args.page)
        except (OSError, ValueError) as error:
            parser.error(str(error))
        raise SystemExit(0 if active else 1)
    if args.page is not None:
        parser.error("--page applies only to inspect")
    if args.command in native:
        native[args.command](args.source, args.directory)
    else:
        action = extract if args.command == "extract" else build
        action(json.loads(args.source.read_text(encoding="utf-8")), args.directory)
