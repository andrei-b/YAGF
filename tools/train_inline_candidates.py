"""Train a CPU-compatible whole-crop classifier for single base/script pairs."""

import argparse
from pathlib import Path
import random
import string

import cv2
import numpy as np
import onnx
import torch
from torch import nn
from torch.nn import functional as F

from inline_math import CANDIDATE_SCHEMA, GLYPHS
from train_inline_math import examples, gtdb_pairs
from train_inline_pairs import fonts, with_accent


class CandidateReader(nn.Module):
    """Read both letters and their relative placement without separating strokes."""

    def __init__(self):
        super().__init__()
        layers = []
        channels = 1
        for units in (24, 48, 96):
            layers.extend([nn.Conv2d(channels, units, 3, padding=1, bias=False),
                           nn.BatchNorm2d(units), nn.ReLU(), nn.MaxPool2d(2)])
            channels = units
        self.features = nn.Sequential(*layers, nn.Conv2d(96, 128, 3, padding=1, bias=False),
                                      nn.BatchNorm2d(128), nn.ReLU(), nn.Flatten())
        self.predict = nn.Sequential(nn.Linear(128*4*5+1, 384, bias=False),
                                     nn.BatchNorm1d(384), nn.ReLU(), nn.Dropout(.2),
                                     nn.Linear(384, 2*len(GLYPHS)+3))

    def forward(self, image, width):
        features = torch.cat((self.features(image), width), dim=1)
        return torch.split(self.predict(features), (len(GLYPHS), len(GLYPHS), 3), dim=1)


def synthetic(rng, families, *, focus=False, subscript_only=False):
    """Print pairs at varying weights, sometimes cutting off strokes or adding a neighbor."""
    letters = string.ascii_letters
    digits = string.digits
    while True:
        family = rng.choices(range(len(families)), [7, 2, 1, 2]+[1]*(len(families)-4))[0]
        face = families[family]
        script = families[1] if family == 0 and rng.random() < .75 else face
        body = rng.choice(letters+digits)
        mark = rng.choice(letters+digits*2+"ijmnklr")
        # Mix hard negatives with full-alphabet pairs. Draw the other
        # letter independently to avoid memorizing specific expressions.
        if focus and rng.random() < .62:
            if family >= 4 and rng.random() < .18:
                body = rng.choice(rng.choice(("LΛA", "σoO", "νv", "γy", "κk")))
            elif rng.random() < .36:
                body = rng.choice(rng.choice(("WVMN", "xyvw", "IJLT", "1lIt", "mnru", "CGOS")))
            else:
                mark = rng.choice(rng.choice(("CcOo", "R1Il", "ijtl", "mnra", "0CO", "2zZ", "kKxX")))
        if rng.random() < .07 and family >= 4:
            if rng.random() < .5:
                body = rng.choice(list(face))
            else:
                mark = rng.choice(list(script))
        if body not in face or mark not in script:
            continue
        a, y = face[body]
        if rng.random() < .08:
            a, y = with_accent(a, y, rng)
        b, top = script[mark]
        h, w = a.shape
        scale = rng.uniform(.57, .81)
        b = cv2.resize(b, None, fx=scale, fy=scale, interpolation=cv2.INTER_AREA)
        role = 1 if subscript_only or rng.random() < .61 else 2
        v = round(top*scale + (rng.uniform(7, 16) if role == 1 else rng.uniform(-31, -19)))
        left = w + rng.randint(-7, 10)
        height = max(y+h, v+len(b))-min(y, v)
        width = left+b.shape[1]
        if width < w+3 or left < 2:
            continue
        canvas = np.zeros((height, width), np.uint8)
        start = min(y, v)
        canvas[y-start:y-start+h, :w] = a
        area = canvas[v-start:v-start+len(b), left:]
        np.maximum(area, b, out=area)
        if rng.random() < .18:
            # Fragments from an adjacent column or the opposite script.
            extra = script[rng.choice(letters+digits)][0]
            rows = min(len(extra), rng.randint(4, 17), height//3)
            cols = min(extra.shape[1], rng.randint(3, 15), width//3)
            side = rng.random() < .25
            x = 0 if side else width-cols
            row = 0 if role == 1 else height-rows
            part = canvas[row:row+rows, x:x+cols]
            np.maximum(part, extra[:rows, :cols], out=part)
        # Registration varies between articles. The extremes remove up to
        # half an index, especially when it is narrower than its base.
        if rng.random() < .72:
            cut = rng.uniform(.05, .32)
            x = rng.randint(0, int(w*cut))
            u = rng.randint(0, int(b.shape[1]*min(.54, 2*cut)))
            t = rng.randint(0, int(height*cut*.63))
            s = rng.randint(0, int(height*cut*.63))
            canvas = canvas[t:height-s, x:width-u]
        size = rng.randint(20, 54)
        length = max(4, round(size*canvas.shape[1]/len(canvas)*rng.uniform(.86, 1.15)))
        ink = cv2.resize(canvas, (length, size), interpolation=cv2.INTER_AREA)
        ink = cv2.GaussianBlur(ink, (3, 3), rng.uniform(.30, .85))
        if rng.random() < .86:
            ink = cv2.threshold(ink, rng.randint(44, 143), 255, cv2.THRESH_BINARY)[1]
        if rng.random() < .14:
            ink = cv2.dilate(ink, np.ones((2, 2), np.uint8))
        x, y, w, h = cv2.boundingRect(ink)
        if min(w, h) < 5:
            continue
        width = max(4, round(w*28/h))
        if width > 64:
            continue
        pixels = cv2.resize(ink[y:y+h, x:x+w], (width, 28))
        yield cv2.resize(pixels, (40, 32)), width/28, (GLYPHS.index(body), GLYPHS.index(mark), role)


def real_samples(args):
    datasets = [examples(f, "train") for f in args.manifest]
    if args.gtdb:
        datasets.append(gtdb_pairs(args.gtdb, "train"))
        if args.additional_gtdb:
            datasets.append(gtdb_pairs(args.additional_gtdb, "train", archive=args.gtdb/"GTDB-1.zip"))
    for dataset in datasets:
        for image, labels in dataset:
            if len(labels) == 2 and (labels[0]-1) % 3 == 0 and (labels[1]-1) % 3:
                target = ((labels[0]-1)//3, (labels[1]-1)//3, (labels[1]-1) % 3)
            else:
                target = (-100, -100, 0)
            x, y, w, h = cv2.boundingRect((image[0] > .2).astype(np.uint8))
            if w > 64 or min(w, h) < 4:
                continue
            patch = np.rint(image[0, y:y+h, x:x+w]*255).astype(np.uint8)
            yield cv2.resize(patch, (40, 32)), w/28, target


def export(model, path):
    model.eval()
    names = ["image", "width", "base", "index", "role"]
    torch.onnx.export(model, (torch.zeros(2, 1, 32, 40), torch.zeros(2, 1)), str(path),
                      opset_version=17, input_names=names[:2], output_names=names[2:],
                      dynamic_axes={name: {0: "batch"} for name in names})
    network = onnx.load(path)
    onnx.helper.set_model_props(network, {"candidate_schema": CANDIDATE_SCHEMA})
    onnx.checker.check_model(network)
    onnx.save(network, path)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--tex", required=True, type=Path)
    parser.add_argument("--manifest", type=Path, action="append", default=[])
    parser.add_argument("--gtdb", type=Path)
    parser.add_argument("--additional-gtdb", type=Path)
    parser.add_argument("--threads", type=int, default=3)
    parser.add_argument("--epochs", type=int, default=30)
    parser.add_argument("--seed", type=int, default=887)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--resume", type=Path, help="continue from a training checkpoint")
    mode.add_argument("--focus-from", type=Path, help="fine-tune a checkpoint on easily confused glyphs")
    args = parser.parse_args()
    if args.epochs < 1 or args.threads < 1 or (args.additional_gtdb and not args.gtdb):
        parser.error("use positive epochs and threads and provide --gtdb for additional articles")
    torch.set_num_threads(args.threads)
    cv2.setNumThreads(1)
    rng = random.Random(args.seed)
    torch.manual_seed(args.seed)
    real = list(real_samples(args))
    print("Training crops:", len(real), flush=True)
    model = CandidateReader().to(memory_format=torch.channels_last)
    focus = args.focus_from is not None
    if focus:
        weights = torch.load(args.focus_from, map_location="cpu", weights_only=True)
        model.load_state_dict(weights["model"])
    opt = torch.optim.AdamW(model.parameters(), lr=.00025 if focus else .0025)
    start = 0
    if args.resume:
        checkpoint = torch.load(args.resume, map_location="cpu", weights_only=True)
        focus = checkpoint.get("focus", False)
        model.load_state_dict(checkpoint["model"])
        opt.load_state_dict(checkpoint["optimizer"])
        start = checkpoint["epoch"]
        rng.setstate(checkpoint["rng"])
        torch.set_rng_state(checkpoint["torch"])
        if start >= args.epochs:
            parser.error("--epochs must be greater than the completed epoch count")
    simulated = synthetic(rng, list(fonts(args.tex)), focus=focus)
    for epoch in range(start, args.epochs):
        if epoch in {int(args.epochs*.68), int(args.epochs*.89)}:
            opt.param_groups[0]["lr"] *= .3
        model.train()
        matches = 0
        batches = 72
        for _ in range(batches):
            batch = [next(simulated) for _ in range(120)]
            if real:
                batch.extend(rng.choices(real, k=8))
            images, widths, labels = zip(*batch)
            data = torch.from_numpy(np.stack(images))[:, None].float()/255
            target = torch.tensor(labels)
            opt.zero_grad()
            outputs = model(data, torch.tensor(widths)[:, None])
            loss = sum(F.cross_entropy(out, target[:, i]) for i, out in enumerate(outputs))
            loss.backward()
            opt.step()
            top = torch.stack([p.detach().argmax(1) for p in outputs], dim=1)
            matches += (top[:120] == target[:120]).all(1).sum().item()
        print(epoch+1, round(matches/(batches*120), 4), flush=True)
        if (epoch+1) % 5 == 0 or epoch+1 == args.epochs:
            torch.save({"model": model.state_dict(), "optimizer": opt.state_dict(), "epoch": epoch+1, "focus": focus,
                        "rng": rng.getstate(), "torch": torch.get_rng_state()}, args.output.with_suffix(".pt"))
            export(model, args.output)


if __name__ == "__main__":
    main()
