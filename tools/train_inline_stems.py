"""Train a small verifier for italic i with a missing dot on simulated scans."""

import argparse
from pathlib import Path
import random

import cv2
import numpy as np
import onnx
import torch
from torch import nn

from inline_math import fit_glyph
from train_inline_pairs import fonts


def templates(families):
    result = []
    for family in families:
        shapes = {}
        for char, (ink, _) in family.items():
            if char in "ij":
                # Drop the detached dot before simulating optics and sampling.
                spaces = np.flatnonzero(ink.max(1) < 40)
                if not len(spaces):
                    continue
                ink = ink[spaces[-1]+1:]
            if len(ink) >= 4:
                shapes[char] = ink
        if "i" in shapes:
            result.append(shapes)
    return result


def examples(rng, faces):
    # Include other narrow stems, short digits, dotless j and damaged letters.
    confusable = "1jltuvrzsxyfk7"
    while True:
        face = rng.choice(faces[:3] if rng.random() < .45 else faces)
        toss = rng.random()
        char = "i" if toss < .29 else rng.choice(confusable if toss < .81 else list(face))
        if char not in face:
            continue
        ink = face[char]
        h, w = ink.shape
        height = rng.uniform(5, 11)
        width = height*w/h*rng.uniform(.85, 1.15)
        matrix = np.float32([[width/w, 0, rng.random()*5+5], [0, height/h, rng.random()*5+5]])
        matrix[:, :2] *= 5
        scan = cv2.warpAffine(ink, matrix, (round(width+3)*5, round(height+3)*5))
        scan = cv2.resize(scan, None, fx=.2, fy=.2, interpolation=cv2.INTER_AREA)
        scan = cv2.GaussianBlur(scan, (3, 3), rng.uniform(.15, .66))
        if rng.random() < .4:
            scan = cv2.threshold(scan, rng.randint(55, 142), 255, cv2.THRESH_BINARY)[1]
        else:
            scan = cv2.convertScaleAbs(scan, alpha=rng.uniform(.92, 1.6))
        if rng.random() < .15:
            scan = scan[:, :max(3, round(scan.shape[1]*rng.uniform(.65, .95)))]
        # Match the resolution of the cropped component in the sequence reader.
        scale = rng.uniform(9, 17)/height
        scan = cv2.resize(scan, None, fx=scale, fy=scale, interpolation=cv2.INTER_LINEAR)
        x, y, w, h = cv2.boundingRect((scan > 85).astype(np.uint8))
        if w >= 3 and h >= 5:
            yield fit_glyph(scan[y:y+h, x:x+w]), int(char == "i")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--tex", required=True, type=Path)
    parser.add_argument("--epochs", type=int, default=20)
    args = parser.parse_args()
    if args.epochs < 1:
        parser.error("use positive epochs")
    torch.manual_seed(931)
    cv2.setNumThreads(1)
    torch.set_num_threads(2)
    samples = examples(random.Random(931), templates(fonts(args.tex)))
    model = nn.Sequential(
        nn.Conv2d(1, 8, 3, padding=1), nn.BatchNorm2d(8), nn.ReLU(), nn.MaxPool2d(2),
        nn.Conv2d(8, 16, 3, padding=1), nn.BatchNorm2d(16), nn.ReLU(), nn.MaxPool2d(2),
        nn.Conv2d(16, 24, 3, padding=1), nn.BatchNorm2d(24), nn.ReLU(), nn.MaxPool2d(2),
        nn.Flatten(), nn.Linear(24*3*3, 32), nn.ReLU(), nn.Linear(32, 2)
    ).to(memory_format=torch.channels_last)
    optimizer = torch.optim.AdamW(model.parameters(), lr=.003)
    batches, size = 72, 128
    for epoch in range(args.epochs):
        if epoch in {int(args.epochs*.65), int(args.epochs*.88)}:
            optimizer.param_groups[0]["lr"] *= .3
        correct = 0
        for _ in range(batches):
            ink, labels = zip(*(next(samples) for _ in range(size)))
            expected = torch.tensor(labels)
            optimizer.zero_grad()
            scores = model(torch.from_numpy(np.stack(ink))[:, None])
            nn.functional.cross_entropy(scores, expected).backward()
            optimizer.step()
            correct += (scores.detach().argmax(1) == expected).sum().item()
        print(epoch+1, round(correct/(batches*size), 4), flush=True)
    torch.onnx.export(model.eval(), torch.zeros(2, 1, 24, 24), args.output,
                      opset_version=17, input_names=["ink"], output_names=["stem"],
                      dynamic_axes={"ink": {0: "marks"}, "stem": {0: "marks"}})
    onnx.checker.check_model(str(args.output))


if __name__ == "__main__":
    main()
