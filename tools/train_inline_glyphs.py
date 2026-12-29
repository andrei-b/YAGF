"""Train a small independent classifier for the ink of separated inline glyphs."""
import argparse
import io
from collections import defaultdict
import json
from pathlib import Path
import random
import string

import cv2
import numpy as np
from PIL import Image, ImageFont
import torch
import onnx
from torch import nn

from inline_math import GLYPHS, GLYPH_SCHEMA, SCHEMA, fit_glyph


def crop_ink(a):
    rows, cols = np.where(a > 68)
    if not len(rows):
        return None
    return a[rows.min():rows.max()+1, cols.min():cols.max()+1]


def templates(tex):
    # Script sizes in Computer Modern have their own designs and stroke widths.
    for family in ("cmmi10", "cmmi7", "cmmi5", "cmmib10", "cmr10", "cmr7", "cmbx10",
                   "cmsy10", "msbm10", "DejaVuSerif.ttf", "DejaVuSerif-Italic.ttf",
                   "LiberationSerif-Italic.ttf", "LiberationSerif-Regular.ttf"):
        path = family
        if not family.endswith(".ttf"):
            path = str(tex / ("symbols" if family == "msbm10" else "cm") / (family+".pfb"))
        font = ImageFont.truetype(path, 60, layout_engine=ImageFont.Layout.BASIC)
        for c in GLYPHS:
            if family in ("msbm10", "cmsy10") and c not in string.ascii_uppercase:
                continue
            if family.startswith("cmmi") and not c.isalpha() and c != "∂":
                continue
            mask = font.getmask(c)
            if mask.getbbox():
                ink = crop_ink(np.asarray(mask, np.uint8).reshape(mask.size[::-1]))
                if ink is not None:
                    yield c, ink


def training_images(manifest):
    for row in json.loads(manifest.read_text()):
        if row.get("split") != "train":
            continue
        if row.get("dataset") != "IBEM" and row.get("reviewed") is not True:
            continue
        with Image.open(manifest.parent / row["image"]) as source:
            image = source.convert("L")
            for ref in row["references"]:
                if ref["text"] not in GLYPHS or len(ref["text"]) != 1:
                    continue
                crop = image.crop(ref["box"]) if "box" in ref else image
                if "box" not in ref and len(row["references"]) != 1:
                    continue
                ink = crop_ink(255 - np.asarray(crop))
                if ink is not None:
                    yield ref["text"], ink


def vary(ink, rng):
    h, w = ink.shape
    scale = rng.uniform(10, 39)/max(h, w)
    size = max(2, round(w*scale*rng.uniform(.85, 1.16))), max(3, round(h*scale))
    pixels = cv2.resize(ink, size, interpolation=cv2.INTER_AREA)
    pixels = cv2.copyMakeBorder(pixels, 2, 2, 2, 2, cv2.BORDER_CONSTANT)
    if rng.random() < .72:
        pixels = cv2.GaussianBlur(pixels, (3, 3), rng.uniform(.25, .75))
        pixels = cv2.threshold(pixels, rng.uniform(60, 142), 255, cv2.THRESH_BINARY)[1]
    result = crop_ink(pixels)
    if result is None:
        result = ink
    # Some OCR boxes cut into the edge of a letter.
    if rng.random() < .25 and min(result.shape) > 6:
        y, x = result.shape
        result = result[rng.randint(0, y//8):y-rng.randint(0, y//8),
                        rng.randint(0, x//8):x-rng.randint(0, x//8)]
    return fit_glyph(result)


def classifier():
    layers = []
    channels = 1
    for units in (16, 32, 64):
        layers.extend([nn.Conv2d(channels, units, 3, padding=1, bias=False),
                       nn.BatchNorm2d(units), nn.ReLU(), nn.MaxPool2d(2)])
        channels = units
    return nn.Sequential(*layers, nn.Flatten(), nn.Linear(64*3*3, 192),
                         nn.ReLU(), nn.Dropout(.2), nn.Linear(192, len(GLYPHS)))


def bundle(sequence, glyphs, output):
    """Combine the two classifiers into one CPU model with independent batch axes."""
    reader = onnx.load(sequence)
    metadata = {p.key: p.value for p in reader.metadata_props}
    if metadata.get("schema") != SCHEMA or "glyph_schema" in metadata:
        raise ValueError("expected a v2 sequence model without a glyph classifier")
    onnx.helper.set_model_props(glyphs, {"glyph_schema": GLYPH_SCHEMA})
    for tensor in [*glyphs.graph.input, *glyphs.graph.output]:
        tensor.type.tensor_type.shape.dim[0].dim_param = "pieces"
    combined = onnx.compose.merge_models(reader, glyphs, io_map=[], prefix2="detail_")
    onnx.checker.check_model(combined)
    onnx.save(combined, output)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--sequence", required=True, type=Path, help="existing v2 inline reader")
    parser.add_argument("--tex", type=Path, required=True, help="directory containing cm/ and symbols/")
    parser.add_argument("--manifest", type=Path, action="append", default=[])
    parser.add_argument("--epochs", type=int, default=18)
    parser.add_argument("--threads", type=int, default=3)
    args = parser.parse_args()
    if args.epochs < 1 or args.threads < 1:
        parser.error("threads and epochs must be positive")
    if args.sequence.resolve() == args.output.resolve():
        parser.error("choose a separate output for the combined model")
    torch.set_num_threads(args.threads)
    cv2.setNumThreads(1)
    rng = random.Random(593)
    torch.manual_seed(593)
    typeset, scans = defaultdict(list), defaultdict(list)
    for c, ink in templates(args.tex):
        typeset[c].append(ink)
    for manifest in args.manifest:
        for c, ink in training_images(manifest):
            scans[c].append(ink)
    print("scan glyphs", sum(map(len, scans.values())), flush=True)
    model = classifier()
    optimizer = torch.optim.AdamW(model.parameters(), lr=.003)
    for epoch in range(args.epochs):
        if epoch == int(.8*args.epochs):
            optimizer.param_groups[0]["lr"] *= .2
        model.train()
        order = list(range(len(GLYPHS)))*128
        rng.shuffle(order)
        correct = 0
        for i in range(0, len(order), 128):
            indices = order[i:i+128]
            batch = []
            for j in indices:
                c = GLYPHS[j]
                choices = scans[c] if scans[c] and rng.random() < .20 else typeset[c]
                batch.append(vary(rng.choice(choices), rng))
            x = torch.from_numpy(np.stack(batch))[:, None]
            y = torch.tensor(indices)
            optimizer.zero_grad()
            logits = model(x)
            loss = nn.functional.cross_entropy(logits, y)
            loss.backward()
            optimizer.step()
            correct += (logits.detach().argmax(1) == y).sum().item()
        print(epoch+1, round(correct/len(order), 4), flush=True)
    model.eval()
    buffer = io.BytesIO()
    torch.onnx.export(model, torch.zeros(1, 1, 24, 24), buffer, opset_version=17,
                      input_names=["ink"], output_names=["symbols"],
                      dynamic_axes={"ink": {0: "pieces"}, "symbols": {0: "pieces"}})
    bundle(args.sequence, onnx.load_model_from_string(buffer.getvalue()), args.output)


if __name__ == "__main__":
    main()
