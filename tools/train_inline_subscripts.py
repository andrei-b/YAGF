"""Train a dedicated subscript classifier using whole pairs and the lower-right ink."""
import argparse
from pathlib import Path
import random

import cv2
import numpy as np
import onnx
import torch
from torch import nn
from torch.nn import functional as F

from inline_math import GLYPHS, SUBSCRIPT_SCHEMA
from train_inline_candidates import CandidateReader, fonts, real_samples, synthetic


class SubscriptReader(nn.Module):
    """Use a full pair for scale and a separate high-detail path for the mark."""

    def __init__(self, general):
        super().__init__()
        self.context = general.features
        self.shared = nn.Sequential(*list(general.predict.children())[:-1])
        self.index = nn.Linear(384, len(GLYPHS))
        head = general.predict[-1]
        start, end = len(GLYPHS), 2*len(GLYPHS)
        with torch.no_grad():
            self.index.weight.copy_(head.weight[start:end])
            self.index.bias.copy_(head.bias[start:end])
        self.detail = nn.Sequential(
            nn.Conv2d(1, 24, 3, padding=1, bias=False), nn.BatchNorm2d(24), nn.ReLU(), nn.MaxPool2d(2),
            nn.Conv2d(24, 40, 3, padding=1, bias=False), nn.BatchNorm2d(40), nn.ReLU(), nn.MaxPool2d(2),
            nn.Conv2d(40, 48, 3, padding=1, bias=False), nn.BatchNorm2d(48), nn.ReLU(), nn.Flatten(),
            nn.Linear(48*6*6, 128, bias=False), nn.BatchNorm1d(128), nn.ReLU(), nn.Dropout(.2),
            nn.Linear(128, len(GLYPHS)))

    def forward(self, image, width):
        context = self.context(image)
        whole = self.index(self.shared(torch.cat((context, width), dim=1)))
        return whole + self.detail(image[:, :, 8:, 16:])


def perturb(sample, rng):
    """Simulate a clipped crop, scan noise or a stroke bridging the two glyphs."""
    image, width, target = sample
    left = rng.randrange(3)
    right = rng.randrange(7)
    bottom = rng.randrange(5)
    patch = cv2.resize(image[:32-bottom, left:40-right], (40, 32))
    width *= (40-left-right)/40 * 32/(32-bottom)
    if rng.random() < .25:
        patch = cv2.dilate(patch, np.ones((2, 2), np.uint8))
    if rng.random() < .35:
        patch = cv2.GaussianBlur(patch, (3, 3), rng.uniform(.3, .9))
    return patch, width, target


def export(model, path):
    names = ["image", "width", "subscript"]
    model.eval()
    torch.onnx.export(model, (torch.zeros(2, 1, 32, 40), torch.zeros(2, 1)), str(path),
                      opset_version=17, input_names=names[:2], output_names=names[2:],
                      dynamic_axes={name: {0: "batch"} for name in names})
    network = onnx.load(path)
    onnx.helper.set_model_props(network, {"subscript_schema": SUBSCRIPT_SCHEMA})
    onnx.checker.check_model(network)
    onnx.save(network, path)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("output", type=Path)
    parser.add_argument("--from-pairs", type=Path, required=True)
    parser.add_argument("--tex", type=Path, required=True)
    parser.add_argument("--manifest", type=Path, action="append", default=[])
    parser.add_argument("--gtdb", type=Path)
    parser.add_argument("--additional-gtdb", type=Path)
    parser.add_argument("--threads", type=int, default=3)
    parser.add_argument("--epochs", type=int, default=12)
    parser.add_argument("--seed", type=int, default=4287)
    args = parser.parse_args()
    if args.epochs < 1 or args.threads < 1 or (args.additional_gtdb and not args.gtdb):
        parser.error("use positive epochs and threads and provide --gtdb for additional articles")
    if args.output.resolve() == args.from_pairs.resolve():
        parser.error("choose a separate ONNX output")
    torch.set_num_threads(args.threads)
    cv2.setNumThreads(1)
    rng = random.Random(args.seed)
    torch.manual_seed(args.seed)
    general = CandidateReader()
    general.load_state_dict(torch.load(args.from_pairs, map_location="cpu", weights_only=True)["model"])
    model = SubscriptReader(general).to(memory_format=torch.channels_last)
    opt = torch.optim.AdamW([{"params": model.detail.parameters(), "lr": .002},
                             {"params": [*model.context.parameters(), *model.shared.parameters(),
                                         *model.index.parameters()], "lr": .0003}])
    real = [row for row in real_samples(args) if row[2][2] == 1]
    print("Subscript training examples:", len(real), flush=True)
    rendered = synthetic(rng, list(fonts(args.tex)), focus=True, subscript_only=True)
    for epoch in range(args.epochs):
        if epoch in {int(args.epochs*.67), int(args.epochs*.88)}:
            for group in opt.param_groups:
                group["lr"] *= .3
        model.train()
        matches = total = 0
        for _ in range(64):
            batch = [next(rendered) for _ in range(108)]
            if real:
                batch.extend(perturb(rng.choice(real), rng) for _ in range(14))
                batch.extend(rng.choices(real, k=6))
            images, widths, labels = zip(*batch)
            data = torch.from_numpy(np.stack(images))[:, None].float()/255
            target = torch.tensor(labels)[:, 1]
            opt.zero_grad()
            logits = model(data, torch.tensor(widths)[:, None])
            loss = F.cross_entropy(logits, target)
            loss.backward()
            opt.step()
            matches += (logits.detach().argmax(1) == target).sum().item()
            total += len(batch)
        print(epoch+1, round(matches/total, 4), flush=True)
        if (epoch+1) % 4 == 0 or epoch+1 == args.epochs:
            export(model, args.output)


if __name__ == "__main__":
    main()
