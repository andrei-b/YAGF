"""Fit the inline pair ranker from training-only predictions and simulated book matches."""

import argparse
from pathlib import Path
import random

import cv2
import numpy as np
import onnx
import torch
from torch import nn

from inline_math import Reader, latex, parse_pair, candidate_features, RANK_SCHEMA
from train_inline_math import examples, gtdb_pairs
from train_inline_candidates import synthetic, fonts


class Capture(Reader):
    """Record the evidence before the ranking pass, including wrong first choices."""
    def _rank(self, chosen, cases, hints):
        for i, votes, retries, details, focused, _ in cases:
            row = chosen[i]
            if row["readings"] and parse_pair(row["readings"][0]["text"]):
                self.samples.append((self.targets[i], (row, votes, retries, details, focused)))


def training_pairs(args):
    datasets = [gtdb_pairs(args.gtdb, "train")]
    if args.additional_gtdb:
        datasets.append(gtdb_pairs(args.additional_gtdb, "train", archive=args.gtdb/"GTDB-1.zip"))
    datasets.extend(examples(path, "train") for path in args.manifest)
    for dataset in datasets:
        for image, labels in dataset:
            if len(labels) == 2 and (labels[1]-1)%3 and not (labels[0]-1)%3:
                yield image, latex(labels)
    rendered = synthetic(random.Random(1863), list(fonts(args.tex)))
    for _ in range(args.samples):
        ink, aspect, (body, mark, role) = next(rendered)
        image = np.zeros((1, 32, 128), np.float32)
        width = round(aspect*28)
        image[0, 2:30, 2:2+width] = cv2.resize(ink, (width, 28))/255.
        yield image, latex([1+3*body, 1+3*mark+role])


def predictions(args):
    from itertools import islice
    reader = Capture(args.model, training_ranker=True)
    if reader.focus is None:
        raise ValueError("both candidate models are required for ranking")
    reader.samples = []
    data = training_pairs(args)
    while batch := list(islice(data, 32)):
        images, reader.targets = zip(*batch)
        reader.read(images)
    return reader.samples


def train(samples, output):
    torch.manual_seed(603)
    rng = random.Random(603)
    inputs, labels = [], []
    for expected, sample in samples:
        target = parse_pair(expected)
        if not target:
            continue
        def add(group):
            for choice, vector in group:
                inputs.append(vector)
                labels.append(choice == target)
        rows = candidate_features(*sample)
        if not rows:
            continue
        add(rows)
        # Simulate both reliable matches and occasional conflicting templates.
        # The real dictionary uses only independent printed evidence.
        if rng.random() < .6:
            a, b, role = target if rng.random() < .94 else rng.choice(rows)[0]
            add(candidate_features(*sample, hint=a+"_^"[role-1]+b))
    if not inputs or not all((any(labels), not all(labels))):
        raise ValueError("need both positive and negative examples")
    x = torch.tensor(np.asarray(inputs, np.float32))
    y = torch.tensor(labels, dtype=torch.float32)
    model = nn.Sequential(nn.Linear(x.size(1), 48), nn.ReLU(), nn.Dropout(.10),
                          nn.Linear(48, 24), nn.ReLU(), nn.Linear(24, 1), nn.Flatten(0))
    optimizer = torch.optim.AdamW(model.parameters(), lr=.003)
    for epoch in range(24):
        for ix in torch.randperm(len(x)).split(256):
            optimizer.zero_grad()
            loss = nn.functional.binary_cross_entropy_with_logits(model(x[ix]), y[ix])
            loss.backward()
            optimizer.step()
    network = nn.Sequential(model, nn.Sigmoid()).eval()
    torch.onnx.export(network, x[:2], str(output), opset_version=17,
                      input_names=["features"], output_names=["score"],
                      dynamic_axes={"features": {0: "candidates"}, "score": {0: "candidates"}})
    exported = onnx.load(output)
    onnx.helper.set_model_props(exported, {"rank_schema": RANK_SCHEMA})
    onnx.checker.check_model(exported)
    onnx.save(exported, output)
    print(f"{len(samples)} crops, {len(x)} candidates, {sum(labels)} positive")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--model", type=Path, required=True)
    parser.add_argument("--tex", type=Path, required=True)
    parser.add_argument("--gtdb", type=Path, required=True)
    parser.add_argument("--additional-gtdb", type=Path)
    parser.add_argument("--manifest", type=Path, action="append", default=[])
    parser.add_argument("--samples", type=int, default=8400)
    args = parser.parse_args()
    if args.samples < 0 or args.output.resolve() == args.model.resolve():
        parser.error("use a nonnegative sample count and a distinct output")
    torch.set_num_threads(1)
    cv2.setNumThreads(1)
    train(predictions(args), args.output)


if __name__ == "__main__":
    main()
