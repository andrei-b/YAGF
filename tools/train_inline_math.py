#!/usr/bin/env python3
"""Train YAGF's small inline math reader and export a CPU ONNX model."""

import argparse
from functools import lru_cache
import json
from pathlib import Path
import random
import string
from tempfile import TemporaryDirectory

import numpy as np
from PIL import Image, ImageDraw, ImageFont, ImageFilter
import torch
from torch import nn
import torch.nn.functional as F

from inline_math import (COMMANDS, GLYPHS, LEGACY_GLYPHS, HEIGHT, WIDTH, MATH_THRESHOLD,
                         SCHEMA, ROLES, Reader, prepare, token, latex)


class InlineMath(nn.Module):
    def __init__(self, wide=False):
        super().__init__()
        layers = []
        channels = 1
        for units, pool in [(16, (2, 2)), (32, (2, 2)), (64, (2, 1)), (96, (2, 1))]:
            layers.extend([nn.Conv2d(channels, units, 3, padding=1, bias=False),
                           nn.BatchNorm2d(units), nn.ReLU(), nn.MaxPool2d(pool)])
            channels = units
        self.features = nn.Sequential(*layers)
        # A local residual branch can start from an existing compact reader.
        # Zero output at initialization preserves all three predictions.
        self.detail = None
        if wide:
            self.detail = nn.Sequential(
                nn.Conv1d(192, 1120, 6, stride=2, padding=2, bias=False),
                nn.BatchNorm1d(1120), nn.GELU(), nn.Dropout(.2),
                nn.ConvTranspose1d(1120, 192, 4, stride=2, padding=1, bias=False))
            nn.init.zeros_(self.detail[-1].weight)
        # Preserve vertical coordinates until after feature extraction.
        self.sequence = nn.LSTM(96*(HEIGHT//16), 96, batch_first=True, bidirectional=True)
        self.glyph = nn.Linear(192, len(GLYPHS)+1)
        self.role = nn.Linear(192, len(ROLES))
        self.context = nn.Linear(192, 2)

    def forward(self, image):
        features = self.features(image).flatten(1, 2)
        if self.detail is not None:
            features = features + self.detail(features)
        sequence, _ = self.sequence(features.transpose(1, 2))
        return self.glyph(sequence), self.role(sequence), self.context(sequence.amax(dim=1))

    def resume(self, state):
        if state["glyph.weight"].shape[0] == len(LEGACY_GLYPHS)+1:
            # Extend the v1 classifier without disturbing the old token IDs.
            state = state.copy()
            for key, param in (("glyph.weight", self.glyph.weight), ("glyph.bias", self.glyph.bias)):
                state[key] = torch.cat((state[key], param.detach()[len(LEGACY_GLYPHS)+1:]))
        if self.detail is None or any(key.startswith("detail.") for key in state):
            self.load_state_dict(state)
        else:
            # Only the new layer may be missing from the compact checkpoint.
            new_layer = {"detail." + k: v for k, v in self.detail.state_dict().items()}
            self.load_state_dict({**state, **new_layer})


def objective(outputs, labels):
    glyphs, roles, context = outputs
    is_math = torch.tensor([bool(row) for row in labels])
    loss = F.cross_entropy(context, is_math.long())
    if not is_math.any():
        return loss
    # Marginalize over all alignments of glyphs AND their roles. The same
    # letter at two different heights must remain two distinct CTC tokens.
    g = glyphs[is_math].log_softmax(-1)
    r = roles[is_math].log_softmax(-1)
    symbols = (g[:, :, 1:, None] + r[:, :, None, :]).flatten(2)
    joint = torch.cat((g[:, :, :1], symbols), -1).transpose(0, 1)
    lengths = [len(row) for row in labels if row]
    targets = torch.tensor([t for row in labels for t in row])
    return loss + F.ctc_loss(joint, targets, [joint.size(0)]*len(lengths), lengths)


@lru_cache(maxsize=256)
def font(path, size):
    return ImageFont.truetype(path, size, layout_engine=ImageFont.Layout.BASIC)


LETTERS = string.ascii_letters + "".join(c for c in COMMANDS if c.isalpha())
# Oversample small glyphs which often collapse to similar shapes after scanning.
CONFUSABLES = ("kKq8d", "i1ltj", "2Zz", "3sS8", "γyv", "nmru", "0Oo", "ΛΔANK")


def script_pair(rng, role, focus=False):
    base = rng.choice(LETTERS)
    if focus:
        index = rng.choice(rng.choice(CONFUSABLES))
    else:
        index = rng.choice(LETTERS + string.digits + "0123456789ijkmnrtγ")
    return [(base, "base"), (index, role)]


def synthetic(rng, fonts, varied=False, pair=None):
    path = rng.choice(fonts)
    size = rng.randint(20, 32)
    image = Image.new("L", (340, 70), 255)
    draw = ImageDraw.Draw(image)
    if pair is None and rng.random() < .23:
        text = rng.choice(("and", "for", "the", "of", "an", "is", "if", "it", "in", "on", "as", "to",
                           "we", "let", "link", "ring", "map", "3D", "2D", "ISO9001", "12kg", "21st",
                           "v1.2", "Fig.", "no.", "group", "from", "proof", "then", "see", "by", "or",
                           "If", "It", "In", "An", "To", "We", "Is", "By", "On", "At", "Or", "No"))
        draw.text((8, 40), text, font=font(path, size), fill=0, anchor="ls")
        labels = []
    else:
        expression = []
        def operand():
            head = rng.choice(LETTERS + "HHEKLPQRStxyπγαβλΔΩ")
            expression.append((head, "base"))
            if rng.random() < .77:
                role = rng.choice(ROLES[1:])
                index = rng.choice("01234567890123123ijknmrtγ" if role == "sub" else "012345678923nki")
                if varied and rng.random() < .5:
                    index = rng.choice(LETTERS + "0123456789ijkmnrtγ")
                expression.append((index, role))
        kind = rng.randrange(10)
        if pair is not None:
            expression = pair
        elif kind == 0:
            expression.extend((ch, "base") for ch in rng.choice(("∂E", "π(L)", "π(K)", "x∈A", "α+β", "2π")))
        elif kind == 1:
            expression.extend((rng.choice(GLYPHS), "base") for _ in range(rng.randint(2, 5)))
        else:
            operand()
            if kind in (2, 3):
                expression.append(("(", "base"))
                operand()
                expression.append((")", "base"))
            elif kind in (4, 5, 6):
                expression.append((rng.choice("=+-∈≤≥≠×"), "base"))
                operand()
        if pair is None and varied and rng.random() < .32:
            expression = script_pair(rng, rng.choice(ROLES[1:]), rng.random() < .5)
        x = 6
        small = round(size*rng.uniform(.55, .76))
        offsets = {"base": 0, "sub": .22, "sup": -.42}
        if varied:
            offsets.update(sub=rng.uniform(.12, .29), sup=rng.uniform(-.51, -.30))
        for char, role in expression:
            # Many math faces use italic variables with upright digits.
            face_path = path
            if path.endswith("latinmodern-math.otf"):
                # Use the mathematical italic alphabet, with upright numbers.
                if char in string.ascii_letters:
                    alphabet = string.ascii_uppercase + string.ascii_lowercase
                    char = "ℎ" if char == "h" else chr(0x1D434 + alphabet.index(char))
                elif "α" <= char <= "ω":
                    char = chr(0x1D6FC + ord(char) - ord("α"))
            elif path.endswith("lmroman10-italic.otf"):
                if char in COMMANDS:
                    face_path = "DejaVuSerif-Italic.ttf"
                elif not char.isalpha():
                    face_path = path.replace("-italic.otf", "-regular.otf")
            face = font(face_path, size if role == "base" else small)
            dy = offsets[role]
            draw.text((x, 40+round(size*dy)), char, font=face, fill=0, anchor="ls")
            x += round(face.getlength(char)) + rng.randint(0, 2)
        labels = [token(c, role) for c, role in expression]
    if varied and rng.random() < .38:
        image = image.filter(ImageFilter.GaussianBlur(rng.uniform(.45, .95)))
        cutoff = rng.randint(144, 214)
        image = image.point(lambda v: 255 if v > cutoff else 0)
    if rng.random() < .4:
        image = image.filter(ImageFilter.GaussianBlur(rng.uniform(.3, 1.0)))
    if rng.random() < .35:
        factor = rng.uniform(.5, .85)
        image = image.resize((round(image.width*factor), round(image.height*factor)))
    return prepare(image), labels


def typeset(rng, tex):
    """Simulate printed math, including optical script sizes and tight scan boxes."""
    em = rng.randint(36, 82)
    image = Image.new("L", (em*10, 2*em), 255)
    draw = ImageDraw.Draw(image)
    x, baseline = 8, round(em*1.25)
    labels = []
    bold = rng.random() < .1

    def put(char, role="base", family=None):
        nonlocal x
        size = em if role == "base" else round(em*rng.uniform(.64, .77))
        if not family:
            family = "cmmi" if char.isalpha() else "cmr"
        design = "10" if role == "base" else rng.choice(("6", "7", "7", "8"))
        if family in ("cmsy", "msbm"):
            design = "10"
        elif bold:
            family = "cmmib" if family == "cmmi" else "cmbx"
            design = "10"
        path = tex / ("symbols" if family == "msbm" else "cm") / (family+design+".pfb")
        face = font(str(path), size)
        y = baseline
        if role == "sub":
            y += round(em*rng.uniform(.12, .23))
        elif role == "sup":
            y -= round(em*rng.uniform(.31, .46))
        draw.text((x, y), char, font=face, fill=0, anchor="ls")
        x += round(face.getlength(char))
        labels.append(token(char, role))

    choice = rng.random()
    if choice < .10:
        # Parenthesized numbers and decimal strings occur in equation references.
        value = str(rng.randint(1, 99))
        if rng.random() < .65:
            value += "."+str(rng.randint(1, 99))
        for char in "("+value+")":
            put(char)
    elif choice < .18:
        for char in rng.choice(("Hom", "Ker", "im", "dim", "log", "sin", "cos", "Tr", "End", "det")):
            put(char, family=rng.choice(("cmr", "cmmi")))
        put("(")
        put(rng.choice(string.ascii_letters))
        put(")")
        if rng.random() < .45:
            put(rng.choice(".,"))
    else:
        special = rng.random() < .12
        if special:
            family = rng.choice(("cmsy", "msbm"))
            for _ in range(rng.choice((1, 1, 2))):
                put(rng.choice(string.ascii_uppercase), family=family)
        else:
            put(rng.choice(string.ascii_letters + "0123456789"))
        x += rng.randint(-1, max(1, em//12))
        put(rng.choice(string.ascii_letters + "0123456789ijkmnrt"), rng.choice(ROLES[1:]))
        if rng.random() < .07:
            put(rng.choice(".,"))
    bounds = image.point(lambda v: 255 if v < 190 else 0).getbbox()
    left, top, right, bottom = bounds
    if rng.random() < .45:
        trim = max(1, (bottom-top)//10)
        left += rng.randint(0, trim)
        right -= rng.randint(0, trim)
        top += rng.randint(0, trim)
        bottom -= rng.randint(0, trim)
    image = image.crop((left, top, right, bottom))
    if rng.random() < .75:
        image = image.filter(ImageFilter.GaussianBlur(rng.uniform(.3, 1.15)))
        cutoff = rng.randint(100, 206)
        image = image.point(lambda v: 255 if v > cutoff else 0)
    return prepare(image), labels


def script_counts(labels):
    roles = [(t-1) % len(ROLES) for t in labels]
    return roles.count(1), roles.count(2)


def balance_scripts(data, rng, fonts):
    # Balance the whole epoch, including repeated real examples and expressions
    # with several indices. Add fresh crops instead of copying rare real scans.
    # Every distinct letter appears as a base and as an index in each role.
    indices = list(LETTERS)
    for role in ROLES[1:]:
        rng.shuffle(indices)
        for base, index in zip(LETTERS, indices, strict=True):
            data.append(synthetic(rng, fonts, True, [(base, "base"), (index, role)]))
    delta = 0
    for _, labels in data:
        sub, sup = script_counts(labels)
        delta += sub - sup
    role = "sup" if delta > 0 else "sub"
    for i in range(abs(delta)):
        data.append(synthetic(rng, fonts, True, script_pair(rng, role, i % 2 == 0)))


def augment(batch):
    # Jitter width, skew and ink weight on copies of the training crops.
    # Keep the left edge fixed and avoid clipping ink near the right edge.
    n = len(batch)
    scale = torch.empty(n).uniform_(.89, 1.16)
    scale[batch[:, :, :, -18:].amax((1, 2, 3)) > .2] = 1.
    affine = torch.zeros(n, 2, 3)
    affine[:, 0, 0] = scale
    affine[:, 0, 1].uniform_(-.018, .018)
    affine[:, 0, 2] = scale - 1
    affine[:, 1, 1].uniform_(.97, 1.07)
    affine[:, 1, 2].uniform_(-.04, .04)
    grid = F.affine_grid(affine, batch.size(), align_corners=False)
    pixels = F.grid_sample(batch, grid, align_corners=False)
    weight = torch.empty(n, 1, 1, 1).uniform_(-.28, .5)
    bold = F.max_pool2d(pixels, 3, 1, 1)
    light = -F.max_pool2d(-pixels, 3, 1, 1)
    return pixels.lerp(torch.where(weight > 0, bold, light), weight.abs())


def examples(manifest, split):
    """Load IBEM references or explicitly reviewed crops. Never train on OCR guesses."""
    for row in json.loads(manifest.read_text()):
        if row.get("split") != split:
            continue
        if row.get("dataset") != "IBEM" and row.get("reviewed") is not True:
            continue
        refs = row["references"]
        labels = [token(g["text"], g["role"]) for g in refs]
        if len(labels)+sum(a == b for a, b in zip(labels, labels[1:])) > WIDTH//4:
            raise ValueError(f"Too many labels for {row['image']}")
        with Image.open(manifest.parent / row["image"]) as image:
            yield prepare(image), labels


def gtdb_pairs(root, split, *, archive=None):
    """Use linked base/script pairs and nearby prose from registered GTDB lines."""
    from gtdb_inline_scripts import read_pages
    articles = {}
    if archive is not None:
        # Additional registered articles can share a volume's annotation file.
        from prepare_mixed_inline_verification import SOURCES
        volumes = {name: (volume, first) for name, volume, _, first, _, _ in SOURCES}
    for row in json.loads((root / "line-manifest.json").read_text()):
        if row["split"] != split:
            continue
        article = row["article"]
        volume, first = volumes[article] if archive is not None else (article, 1)
        if volume not in articles:
            pages = read_pages(archive or root / "GTDB-1.zip", volume)
            if archive is None:
                articles[volume] = dict(enumerate(pages, 1))
            else:
                articles[volume] = {int(Path(sheet).stem.rsplit("_", 1)[-1]): (sheet, lines)
                                    for sheet, lines in pages}
        line = int(Path(row["image"]).stem.split("-")[-1])
        glyphs = articles[volume][first+row["page"]-1][1][line]
        refs = row["references"]
        if len(glyphs) != len(refs):
            raise ValueError(f"Unaligned annotations for {row['image']}")
        used_prose = False
        with Image.open(root / row["image"]) as image:
            for i, (a, b) in enumerate(zip(refs, refs[1:])):
                if not a["text"] or not b["text"] or a["role"] != "base":
                    continue
                first, second = glyphs[i:i+2]
                if first.math and second.math and second.parent == first.number and b["role"] in ("sub", "sup"):
                    labels = [token(a["text"]), token(b["text"], b["role"])]
                elif not used_prose and not first.math and not second.math and b["role"] == "base":
                    labels = []
                else:
                    continue
                x, y, right, bottom = a["box"]
                left, top, end, lower = b["box"]
                if left <= x or end <= right or left-right > (bottom-y)*.5:
                    continue
                box = (x, min(y, top), end, max(bottom, lower))
                try:
                    pixels = prepare(image.crop(box))
                except ValueError:
                    continue
                used_prose |= not labels
                yield pixels, labels


def export(model, path):
    import onnx
    model.eval()
    names = ["image", "glyphs", "roles", "context"]
    sample = torch.zeros(1, 1, HEIGHT, WIDTH)
    torch.onnx.export(model, sample, str(path), input_names=names[:1], output_names=names[1:],
                      opset_version=17, dynamic_axes={name: {0: "batch"} for name in names})
    graph = onnx.load(path)
    onnx.helper.set_model_props(graph, {"schema": SCHEMA})
    onnx.checker.check_model(graph)
    onnx.save(graph, path)


def score(reader, data):
    exact = total = correct = prose = false_positive = 0
    scripts = {key: 0 for key in ("sub", "sup", "sub_exact", "sup_exact")}
    for start in range(0, len(data), 32):
        batch = data[start:start+32]
        outputs = reader.read([x for x, _ in batch])
        for (_, labels), out in zip(batch, outputs, strict=True):
            math = out["math"] >= MATH_THRESHOLD
            correct += math == bool(labels)
            if labels:
                total += 1
                match = bool(math and out["readings"] and out["readings"][0]["text"] == latex(labels))
                exact += match
                for role, count in zip(ROLES[1:], script_counts(labels)):
                    if count:
                        scripts[role] += 1
                        scripts[role+"_exact"] += match
            else:
                prose += 1
                false_positive += int(math)
    return dict(exact=exact, formulas=total, context_correct=correct, samples=len(data),
                prose=prose, prose_as_math=false_positive, **scripts)


def development_score(metrics):
    # Give each script equal influence even when most examples are subscripts.
    rates = []
    for field, hits in (("formulas", "exact"), ("sub", "sub_exact"), ("sup", "sup_exact")):
        values = [s[hits]/s[field] for s in metrics if s[field]]
        if values:
            rates.append(np.mean(values))
    rejection = [1-s["prose_as_math"]/s["prose"] for s in metrics if s["prose"]]
    if rejection:
        rates.append(np.mean(rejection))
    return float(np.mean(rates)) if rates else 0


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--manifest", type=Path, action="append", default=[])
    parser.add_argument("--gtdb", type=Path)
    parser.add_argument("--tex", type=Path, help="sample Computer Modern from an AMS Type 1 font directory")
    parser.add_argument("--font", action="append", default=[])
    parser.add_argument("--samples", type=int, default=12000)
    parser.add_argument("--epochs", type=int, default=15)
    parser.add_argument("--batch", type=int, default=48)
    parser.add_argument("--seed", type=int, default=127)
    parser.add_argument("--threads", type=int, default=2)
    parser.add_argument("--learning-rate", type=float, help="override the initial learning rate for fine-tuning")
    parser.add_argument("--resume", type=Path)
    parser.add_argument("--wide", action="store_true", help="add the local feature branch (about 10 MB)")
    parser.add_argument("--augment", action="store_true", help="refresh synthetic training samples and jitter scans each epoch")
    parser.add_argument("--best", action="store_true", help="save the best development score across epochs")
    parser.add_argument("--evaluate", choices=["dev", "test"],
                        help="score the existing ONNX file without fitting or changing it")
    args = parser.parse_args()
    if args.output.suffix != ".onnx":
        parser.error("output must end in .onnx")
    if args.evaluate:
        if not (args.manifest or args.gtdb):
            parser.error("evaluation requires --manifest or --gtdb")
        reader = Reader(args.output)
        for path in args.manifest:
            print(path, score(reader, list(examples(path, args.evaluate))))
        if args.gtdb:
            print(args.gtdb, score(reader, list(gtdb_pairs(args.gtdb, args.evaluate))))
        return
    if min(args.epochs, args.batch, args.threads) < 1 or args.samples < 0:
        parser.error("batch, epochs and threads must be positive, samples must be nonnegative")
    if args.learning_rate is not None and not (0 < args.learning_rate < float("inf")):
        parser.error("learning rate must be finite and positive")
    torch.set_num_threads(args.threads)
    torch.manual_seed(args.seed)
    rng = random.Random(args.seed)
    fonts = args.font or ["DejaVuSerif.ttf", "DejaVuSerif-Italic.ttf", "DejaVuSans.ttf"]
    model = InlineMath(args.wide)
    if args.resume:
        model.resume(torch.load(args.resume, weights_only=True, map_location="cpu"))
    print("parameters", sum(p.numel() for p in model.parameters()), flush=True)
    real = [item for path in args.manifest for item in examples(path, "train")]
    pairs = list(gtdb_pairs(args.gtdb, "train")) if args.gtdb else []
    if not (args.samples or real or pairs):
        parser.error("no training examples")
    valid = [list(examples(path, "dev")) for path in args.manifest]
    if args.gtdb:
        valid.append(list(gtdb_pairs(args.gtdb, "dev")))
    if args.best and not any(valid):
        parser.error("--best requires labeled development examples")
    dev_rng = random.Random(args.seed + 1)
    controls = [synthetic(dev_rng, fonts) for _ in range(256)]
    learning_rate = args.learning_rate
    if learning_rate is None:
        learning_rate = .002 if not args.resume else (.00025 if args.augment else .0005)
    optimizer = torch.optim.AdamW(model.parameters(), lr=learning_rate)
    print("synthetic", args.samples, "real", len(real), "pairs", len(pairs), "dev", list(map(len, valid)), flush=True)
    best = -1
    for epoch in range(args.epochs):
        model.train()
        if not epoch or args.augment:
            data = [typeset(rng, args.tex) if args.tex and rng.random() < .60
                    else synthetic(rng, fonts, args.augment) for _ in range(args.samples)] + real*4 + pairs
            if args.samples:
                balance_scripts(data, rng, fonts)
        rng.shuffle(data)
        losses = []
        for start in range(0, len(data), args.batch):
            pixels, labels = zip(*data[start:start+args.batch])
            optimizer.zero_grad()
            batch = torch.from_numpy(np.stack(pixels))
            if args.augment:
                batch = augment(batch)
            loss = objective(model(batch), labels)
            loss.backward()
            nn.utils.clip_grad_norm_(model.parameters(), 5, error_if_nonfinite=True)
            optimizer.step()
            losses.append(loss.item())
        if args.epochs > 2 and epoch+1 == int(args.epochs*.8):
            optimizer.param_groups[0]["lr"] *= .3
        with TemporaryDirectory(dir=args.output.parent) as temp:
            candidate = Path(temp) / "candidate.onnx"
            export(model, candidate)
            reader = Reader(candidate)
            metrics = [score(reader, rows) for rows in valid if rows]
            quality = development_score(metrics)
            save = not args.best or quality > best
            if save:
                best = quality
                torch.save(model.state_dict(), args.output.with_suffix(".pt"))
                candidate.replace(args.output)
            print(epoch+1, round(float(np.mean(losses)), 3), "synthetic", score(reader, controls),
                  "real", metrics, "quality", round(quality, 4), "saved" if save else "", flush=True)


if __name__ == "__main__":
    main()
