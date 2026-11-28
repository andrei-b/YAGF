"""Detect page formulas with PDF-Extract-Kit and transcribe their source crops."""
import argparse
import hashlib
import json
import math
import os
from pathlib import Path
import re
import sys
import time

import numpy as np
from PIL import Image


INCOMPLETE_FORMULA = "UniMERNet returned no complete formula"
LATEX_STRUCTURE = re.compile(r"\\(begin|end)\s*\{([^{}]+)\}|\\[A-Za-z]+|\\.|[{}]")
SINGLE_ROW_ARRAY = re.compile(r"\\begin\s*\{\s*array\s*\}\s*\{[lcr\s]+\}(.*?)\\end\s*\{\s*array\s*\}", re.DOTALL)


def complete_latex(text):
    if not text.strip():
        return False
    braces = 0
    environments = []
    for match in LATEX_STRUCTURE.finditer(text):
        command, environment = match.groups()
        token = match.group()
        if command == "begin":
            environments.append(environment.strip())
        elif command == "end":
            if not environments or environments.pop() != environment.strip():
                return False
        elif token in (r"\begin", r"\end"):
            return False
        elif token == "{":
            braces += 1
        elif token == "}":
            braces -= 1
            if braces < 0:
                return False
    return braces == 0 and not environments


def detect(path):
    from ultralytics import YOLO
    weights = Path(os.environ["YAGF_MFD_WEIGHTS"])
    with weights.open("rb") as stream:
        if hashlib.file_digest(stream, "sha256").hexdigest() != "41029d5abb9b0b6df825ecaf8adf9151762ea0688ac0fc4ea0ea34ab9a5808fc":
            raise ValueError("Unexpected PDF-Extract-Kit detector checkpoint")
    detector = YOLO(str(weights), task="detect")
    result = detector.predict(str(path), imgsz=1280, conf=0.25, iou=0.45, device="cpu", verbose=False)[0]
    height, width = result.orig_shape
    regions = {}
    for xyxy, label in zip(result.boxes.xyxy.tolist(), result.boxes.cls.tolist(), strict=True):
        x, y, r, b = xyxy
        box = max(0, math.floor(x)), max(0, math.floor(y)), min(width, math.ceil(r)), min(height, math.ceil(b))
        if box[2] > box[0] and box[3] > box[1]:
            regions.setdefault(box, result.names[int(label)])
    return sorted(regions.items(), key=lambda item: (item[0][1]+item[0][3], item[0][0]))


def decode(model, views, timeout, max_tokens=256):
    import torch
    from transformers import VisionEncoderDecoderModel
    pixels = torch.stack(views)
    if pixels.shape[1] == 1:
        pixels = pixels.repeat(1, 3, 1, 1)
    tokens = VisionEncoderDecoderModel.generate(
        model, pixel_values=pixels, do_sample=False, max_new_tokens=max_tokens,
        max_time=timeout, forced_eos_token_id=None, decoder_start_token_id=model.tokenizer.bos_token_id)
    decoded = model._decode_generate_outputs(tokens, return_full_result=False)["fixed_str"]
    return [latex.strip() if model.tokenizer.eos_token_id in ids[1:].tolist() and complete_latex(latex) else ""
            for ids, latex in zip(tokens, decoded, strict=True)]


def separate_display_rows(gray, box, *, preserve_all=False):
    """Find stacked, independently spaced ink bands inside a failed crop."""
    x, y, right, bottom = box
    width, height = right - x, bottom - y
    if height < 48 or width < height:
        return []
    ink = np.asarray(gray.crop(box)) < 160
    occupied = ink.any(axis=1)
    if not occupied.any():
        return []
    blank_bands = np.flatnonzero(np.diff(np.r_[True, occupied, True])).reshape(-1, 2)
    min_gap = max(4, min(8, height // 40))
    min_band = max(12, height // 12)
    cuts = [0, height]
    for start, end in sorted(blank_bands, key=lambda gap: gap[0] - gap[1]):
        if start == 0 or end == height or end - start < min_gap:
            continue
        middle = int((start + end) // 2)
        if all(abs(middle - other) >= min_band for other in cuts):
            cuts.append(middle)
    if not 3 <= len(cuts) <= 5:
        return []

    bands = []
    cuts.sort()
    for top, end in zip(cuts, cuts[1:]):
        ys, xs = np.nonzero(ink[top:end])
        if not ys.size:
            continue
        ink_height = int(ys.max() - ys.min() + 1)
        left, last = int(xs.min()), int(xs.max()) + 1
        if ink_height >= 10 and last - left >= ink_height:
            margin = max(2, ink_height // 10)
            bands.append((ink_height, (x + max(0, left - margin), y + top,
                                      x + min(width, last + margin), y + end)))
    if not bands:
        return []
    if preserve_all:
        # Reassembly must account for every physical row, including shorter
        # continuation lines underneath a tall fraction.
        return [band for _, band in bands] if len(bands) == len(cuts) - 1 else []
    # Very short bands often contain prose above a displayed derivation, an
    # equation number, or a piece of a divided fraction.
    tallest = max(ink_height for ink_height, _ in bands)
    boxes = [band for ink_height, band in bands if ink_height * 2 >= tallest]
    return boxes if len(boxes) >= 2 else []


def relation_offset(latex):
    """A retry must read a complete equation/inequality or a continuation row."""
    depth = 0
    relation = None
    for token in re.finditer(r"\\[A-Za-z]+|\\.|[{}=<>]", latex):
        value = token.group()
        if value == "{":
            depth += 1
        elif value == "}":
            depth -= 1
            if depth < 0:
                return None
        elif relation is None and depth == 0 and value in {
                "=", "<", ">", r"\le", r"\leq", r"\ge", r"\geq", r"\approx", r"\equiv", r"\ne", r"\neq"}:
            if re.search(r"[\w\\]", latex[token.end():]):
                relation = token.start()
    return relation if depth == 0 else None


def has_complete_relation(latex):
    return complete_latex(latex) and relation_offset(latex) is not None


def unwrap_row_group(text):
    """Remove outer grouping that encloses the entire row or array cell."""
    while text.startswith("{") and text.endswith("}") and complete_latex(text[1:-1]):
        text = text[1:-1].strip()
    return text


def reassemble_display_rows(readings):
    """Keep a separated derivation as one editable formula."""
    rows, offsets = [], []
    for reading in readings:
        row = unwrap_row_group(reading.strip())
        # UniMERNet can use single-row arrays to represent a wide gap between
        # operands. Within a verified row, remove the table alignment wrapper.
        array = SINGLE_ROW_ARRAY.fullmatch(row)
        if array:
            row = " ".join(unwrap_row_group(cell.strip()) for cell in re.split(r"(?<!\\)&", array[1]))
        if any(mark in row for mark in (r"\\", r"\begin", r"\end")) or not complete_latex(row):
            return ""
        offset = relation_offset(row)
        if offset is None:
            return ""
        rows.append(row)
        offsets.append(offset)
    if len(rows) < 2 or offsets[0] == 0:
        return ""
    environment = "gathered"
    if 0 in offsets[1:]:
        environment = "aligned"
        rows = [row[:offset] + "&" + row[offset:] for row, offset in zip(rows, offsets, strict=True)]
    return rf"\begin{{{environment}}}" + r" \\ ".join(rows) + rf"\end{{{environment}}}"


def recover_display_formula(image, model, box, deadline, timeout, max_tokens=256):
    if time.monotonic() >= deadline:
        return ""
    crop = image.crop(box)
    bands = separate_display_rows(crop.convert("L"), (0, 0, *crop.size), preserve_all=True)
    if not bands:
        return ""
    try:
        views = [model.transform(np.asarray(crop.crop(band).convert("RGB"))) for band in bands]
        remaining = deadline - time.monotonic()
        if remaining > 0:
            return reassemble_display_rows(decode(model, views, min(remaining, timeout), max_tokens))
    except (RuntimeError, ValueError):
        pass
    return ""


def substantially_overlaps(first, second):
    x, y, right, bottom = first
    a, b, c, d = second
    shared = max(0, min(right, c) - max(x, a)) * max(0, min(bottom, d) - max(y, b))
    return shared * 2 >= min((right - x) * (bottom - y), (c - a) * (d - b))


def retry_display_rows(image, model, rows, deadline, timeout):
    """Spend spare page time on failed detector crops, keeping completed readings."""
    if time.monotonic() >= deadline:
        return []
    seen = set()
    completed = []
    candidates = []
    for row in rows:
        x, y, width, height = row["box"]
        parent = (x, y, x + width, y + height)
        seen.add(parent)
        if row.get("text"):
            completed.append(parent)
        elif row["label"] == "isolated" and row.get("error") == INCOMPLETE_FORMULA:
            candidates.append((parent, row["box"]))

    if not candidates:
        return []
    gray = image.convert("L")
    recovered = []
    for parent, parent_box in candidates:
        if time.monotonic() >= deadline:
            break
        bands = [box for box in separate_display_rows(gray, parent)
                 if box not in seen and not any(substantially_overlaps(box, old) for old in completed)]
        for start in range(0, len(bands), 3):
            batch = bands[start:start + 3]
            try:
                views = [model.transform(np.asarray(image.crop(box).convert("RGB"))) for box in batch]
                remaining = deadline - time.monotonic()
                if remaining <= 0:
                    break
                readings = decode(model, views, min(remaining, timeout))
            except (RuntimeError, ValueError):
                continue
            for box, text in zip(batch, readings, strict=True):
                if not has_complete_relation(text):
                    continue
                x, y, right, bottom = box
                recovered.append(dict(box=[x, y, right - x, bottom - y], text=text,
                                      label="isolated", retry_parent=parent_box))
                seen.add(box)
                completed.append(box)
    return recovered


def recognize(args):
    import torch
    sys.path.insert(0, str(Path(os.environ["YAGF_UNIMERNET_SOURCE"]).resolve()))
    from mineru.model.mfr.unimernet.unimernet_hf import UnimernetModel
    deadline = time.monotonic() + args.time_budget
    torch.set_num_threads(2)
    torch.set_num_interop_threads(1)
    regions = ([(box, "isolated") for box in json.loads(Path(args.boxes).read_text())]
               if args.boxes else detect(args.image))
    if not regions:
        return []
    model = UnimernetModel.from_pretrained(os.environ["YAGF_UNIMERNET_WEIGHTS"], local_files_only=True).eval()
    rows = []
    with Image.open(args.image) as image, torch.inference_mode():
        for start in range(0, len(regions), 3):
            batch = regions[start:start+3]
            entries = []
            views = []
            for (x, y, r, b), label in batch:
                if not (0 <= x < r <= image.width and 0 <= y < b <= image.height):
                    raise ValueError("Invalid formula crop")
                entries.append(dict(box=[x, y, r-x, b-y], label=label))
                views.append(model.transform(np.asarray(image.crop((x, y, r, b)).convert("RGB"))))
            remaining = deadline - time.monotonic()
            if remaining <= 0:
                for entry in entries:
                    entry["error"] = "Formula time budget exhausted"
            else:
                try:
                    readings = decode(model, views, min(remaining, args.crop_timeout))
                    for entry, latex in zip(entries, readings, strict=True):
                        if latex:
                            entry["text"] = latex
                        else:
                            entry["error"] = INCOMPLETE_FORMULA
                except (RuntimeError, ValueError) as error:
                    for entry in entries:
                        entry["error"] = str(error)
            rows.extend(entries)
            print("YAGF_PROGRESS "+json.dumps(dict(done=len(rows), total=len(regions))), file=sys.stderr, flush=True)
        retry_deadline = min(deadline, time.monotonic() + args.crop_timeout)
        if not args.boxes:
            recovered = retry_display_rows(image, model, rows, retry_deadline, args.crop_timeout)
            if recovered:
                rows.extend(recovered)
                rows.sort(key=lambda row: (2 * row["box"][1] + row["box"][3], row["box"][0]))
        else:
            for entry in rows:
                if time.monotonic() >= retry_deadline:
                    break
                if entry.get("error") != INCOMPLETE_FORMULA:
                    continue
                x, y, width, height = entry["box"]
                text = recover_display_formula(image, model, (x, y, x + width, y + height),
                                               retry_deadline, args.crop_timeout)
                if text:
                    entry.pop("error")
                    entry.update(text=text, retry="display_rows")
    return rows


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("image")
    parser.add_argument("boxes", nargs="?")
    parser.add_argument("--time-budget", type=float, default=300)
    parser.add_argument("--crop-timeout", type=float, default=40)
    # Model libraries occasionally print startup diagnostics to stdout.
    from contextlib import redirect_stdout
    with redirect_stdout(sys.stderr):
        results = recognize(parser.parse_args())
    print(json.dumps(results))
