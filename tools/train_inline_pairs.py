"""Train an optional base/index classifier on simulated scans of typeset pairs."""

import argparse
import io
from pathlib import Path
import random
import string

import cv2
import numpy as np
import onnx
from PIL import ImageFont
import torch
from torch import nn

from inline_math import GLYPHS, GLYPH_SCHEMA, PAIR_SCHEMA, fit_glyph

LETTERS = string.ascii_letters
DIGITS = string.digits
GREEK = ''.join(c for c in GLYPHS if not c.isascii() and c.isalpha())
ALPHABET = LETTERS + DIGITS + GREEK + "∂∞"


class PairReader(nn.Module):
    """The two glyphs share a shape encoder, then exchange size and style cues."""
    def __init__(self):
        super().__init__()
        layers = []
        channels = 1
        for units in (16, 32, 64):
            layers.extend([nn.Conv2d(channels, units, 3, padding=1, bias=False),
                           nn.BatchNorm2d(units), nn.ReLU(), nn.MaxPool2d(2)])
            channels = units
        self.shapes = nn.Sequential(*layers, nn.Flatten(), nn.Linear(64*3*3, 224),
                                    nn.BatchNorm1d(224), nn.ReLU())
        self.layout = nn.Sequential(nn.Linear(4, 48), nn.BatchNorm1d(48), nn.ReLU())
        self.predict = nn.Sequential(nn.Linear(224*2+48, 256), nn.ReLU(), nn.Dropout(.15),
                                     nn.Linear(256, len(GLYPHS)))

    def forward(self, ink, layout):
        bodies = self.shapes(ink.flatten(0, 1)).reshape(-1, 2, 224)
        features = torch.cat((bodies, bodies.flip(1), self.layout(layout)[:, None].expand(-1, 2, -1)), 2)
        return self.predict(features)


def fonts(tex):
    for family in ("cmmi10", "cmmi7", "cmmi5", "cmmib10", "LiberationSerif-Italic.ttf",
                   "LiberationSerif-BoldItalic.ttf", "LiberationSerif-Regular.ttf",
                   "LiberationSerif-Bold.ttf", "DejaVuSerif-Italic.ttf",
                   "DejaVuSerif-BoldItalic.ttf", "DejaVuSerif-Bold.ttf",
                   "FreeSerifItalic.ttf", "FreeSerifBoldItalic.ttf"):
        if family.startswith("cmmi"):
            path = str(tex / "cm" / (family + ".pfb"))
            upright = str(tex / "cm" / ("cmbx10.pfb" if "b" in family else "cmr10.pfb"))
        else:
            path = family
            upright = family.replace("-Italic", "-Regular" if family.startswith("Liberation") else "").replace("Italic", "")
        result = {}
        for file in dict.fromkeys((path, upright)):
            face = ImageFont.truetype(file, 64, layout_engine=ImageFont.Layout.BASIC)
            for c in ALPHABET:
                if file != (upright if c.isdigit() else path):
                    continue
                mask = face.getmask(c)
                if mask.getbbox():
                    x, y, u, v = mask.getbbox()
                    top = face.getbbox(c, anchor="ls")[1]+y
                    result[c] = (np.array(mask, np.uint8).reshape(mask.size[::-1])[y:v, x:u], top)
        yield result


def with_accent(ink, top, rng):
    """Simulate a detached hat or bar above the letter in a noisy scan."""
    h, w = ink.shape
    width = max(4, round(w*rng.uniform(.4, .75)))
    height = max(2, round(.18*h))
    accent = np.zeros((height+rng.randint(1, 3), w), np.uint8)
    start = (w-width)//2
    if rng.random() < .75:
        points = np.array([(start, height-1), (w//2, 0), (start+width-1, height-1)])
        cv2.polylines(accent, [points], False, 255, 1 + (h > 14))
    else:
        accent[:2, start:start+width] = 255
    return np.vstack([accent, ink]), top-len(accent)


def print_glyph(template, scale, width, gain, rng, script):
    src, top = template
    h, w = src.shape
    shape = (max(3, round(w*scale*width)), max(4, round(h*scale)))
    ink = cv2.resize(src, shape, interpolation=cv2.INTER_AREA)
    # Represent ink spread before the box is cut from the printed page.
    ink = cv2.copyMakeBorder(ink, 2, 2, 2, 2, cv2.BORDER_CONSTANT)
    ink = cv2.GaussianBlur(ink, (3, 3), rng.uniform(.3, .85))
    if rng.random() < .9:
        ink = cv2.threshold(ink, gain, 255, cv2.THRESH_BINARY)[1]
    if rng.random() < .22:
        ink = cv2.dilate(ink, np.ones((2, 2), np.uint8))
    x, y, w, h = cv2.boundingRect((ink > 64).astype(np.uint8))
    if w < 2 or h < 3:
        return None
    left = rng.randint(0, w//(12 if script else 7))
    right = rng.randint(0, int(w*.48)) if script and rng.random() < .62 else rng.randint(0, w//10)
    upper = rng.randint(0, h//8)
    lower = rng.randint(0, h//10)
    cut = ink[y+upper:y+h-lower, x+left:x+w-right]
    return cut, round(top*scale)+y-2+upper


def pairs(rng, families):
    while True:
        faces = rng.choice(families)
        chars = [rng.choice(LETTERS if rng.random() < .8 else ALPHABET),
                 rng.choice(LETTERS + DIGITS*2 if rng.random() < .8 else ALPHABET)]
        if any(c not in faces for c in chars):
            continue
        scale = rng.uniform(.30, .76)
        width = rng.uniform(.86, 1.16)
        gain = rng.uniform(45, 154)
        first = print_glyph(faces[chars[0]], scale, width, gain, rng, False)
        # Some books use different optical sizes for script letters.
        script = families[1] if faces is families[0] and rng.random() < .65 else faces
        second = print_glyph(script[chars[1]], scale*rng.uniform(.56, .76), width, gain, rng, True)
        if first is None or second is None:
            continue
        a, y = first
        b, v = second
        if chars[0].isalpha() and min(a.shape) >= 8 and rng.random() < .12:
            a, y = with_accent(a, y, rng)
        if chars[1] in "ij" and rng.random() < .38:
            # At small sizes a dot can be lost when binarizing the page.
            empty = np.flatnonzero(b.max(1) < 70)
            gap = empty[empty < len(b)//2]
            if len(gap):
                v += gap[-1]+1
                b = b[gap[-1]+1:]
        v += round(64*scale*(rng.uniform(.12, .26) if rng.random() < .6 else rng.uniform(-.48, -.3)))
        h, w = a.shape
        height, length = b.shape
        offset = (v+height/2-y-h/2)/h
        if not (.20 <= abs(offset) <= 1 and .24 <= height/h <= 1.15):
            continue
        # The sequence reader fits the entire crop into the same 28-pixel band.
        factor = 28/(max(y+h, v+height)-min(y, v))
        def normalize(glyph):
            rows, cols = glyph.shape
            size = max(2, round(cols*factor)), max(3, round(rows*factor))
            scaled = cv2.resize(glyph, size, interpolation=cv2.INTER_LINEAR)
            return fit_glyph(scaled)
        yield [normalize(a), normalize(b)], [w/h, length/h, height/h, offset], [GLYPHS.index(c) for c in chars]


def bundle(source, reader, path):
    reader.eval()
    buffer = io.BytesIO()
    torch.onnx.export(reader, (torch.zeros(2, 2, 1, 24, 24), torch.zeros(2, 4)),
                      buffer, opset_version=17, input_names=["ink", "layout"], output_names=["symbols"],
                      dynamic_axes={name: {0: "pairs"} for name in ("ink", "layout", "symbols")})
    model = onnx.load(source)
    props = {p.key: p.value for p in model.metadata_props}
    if props.get("glyph_schema") != GLYPH_SCHEMA or "pair_schema" in props:
        raise ValueError("expected an inline model with the independent glyph reader")
    extra = onnx.load_model_from_string(buffer.getvalue())
    onnx.helper.set_model_props(extra, {"pair_schema": PAIR_SCHEMA})
    combined = onnx.compose.merge_models(model, extra, io_map=[], prefix2="pair_")
    onnx.checker.check_model(combined)
    onnx.save(combined, path)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--hybrid", required=True, type=Path)
    parser.add_argument("--tex", required=True, type=Path)
    parser.add_argument("--epochs", type=int, default=26)
    parser.add_argument("--threads", type=int, default=3)
    args = parser.parse_args()
    if args.epochs < 1 or args.threads < 1 or args.output.resolve() == args.hybrid.resolve():
        parser.error("use positive epochs and threads and a separate output")
    torch.set_num_threads(args.threads)
    cv2.setNumThreads(1)
    rng = random.Random(389)
    torch.manual_seed(389)
    samples = pairs(rng, list(fonts(args.tex)))
    model = PairReader().to(memory_format=torch.channels_last)
    optimizer = torch.optim.AdamW(model.parameters(), lr=.0025)
    batches, batch_size = 84, 128
    for epoch in range(args.epochs):
        if epoch in {int(args.epochs*.65), int(args.epochs*.88)}:
            optimizer.param_groups[0]["lr"] *= .3
        correct = 0
        model.train()
        for _ in range(batches):
            pixels, sizes, labels = zip(*(next(samples) for _ in range(batch_size)))
            images = torch.from_numpy(np.array(pixels))[:, :, None]
            targets = torch.tensor(labels)
            optimizer.zero_grad()
            logits = model(images, torch.tensor(sizes, dtype=torch.float32))
            loss = nn.functional.cross_entropy(logits.flatten(0, 1), targets.flatten())
            loss.backward()
            optimizer.step()
            correct += (logits.detach().argmax(2) == targets).all(1).sum().item()
        print(epoch+1, round(correct/(batches*batch_size), 4), flush=True)
    bundle(args.hybrid, model, args.output)


if __name__ == "__main__":
    main()
