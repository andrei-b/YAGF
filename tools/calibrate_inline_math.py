"""Fit review confidence on development crops with simulated book confirmations."""

import argparse
from itertools import chain, islice
from pathlib import Path

import numpy as np

from inline_math import Reader, book_features, latex
from train_inline_math import examples, gtdb_pairs


class Capture(Reader):
    def _rank(self, chosen, cases, hints):
        super()._rank(chosen, cases, hints)
        for i, *context in cases:
            result = chosen[i]
            readings = result["readings"]
            for entry in readings[1:]:
                features = book_features(result, entry, *context)
                if features is not None:
                    self.rows.append((features, self.targets[i] == entry["text"], len(readings)))


def fit(rows):
    """Regularized logistic calibration with the ranker's simulated book noise."""
    if not rows or len({correct for _, correct, _ in rows}) != 2:
        raise ValueError("need both correct and incorrect alternatives")
    features, correct, count = zip(*rows)
    x = np.asarray(features, dtype=np.float64)
    y = np.asarray(correct, dtype=np.float64)
    # As in train_inline_ranker, simulate a correct hint 94% of the time
    # and a random choice otherwise. Integrate both cases without sampling.
    weight = .94*y + .06/np.asarray(count)
    beta = np.zeros(x.shape[1])
    penalty = .35*np.eye(len(beta))
    penalty[0, 0] = 0.
    for _ in range(25):
        p = 1./(1.+np.exp(-x @ beta))
        hessian = x.T @ ((weight*p*(1-p))[:, None]*x) + penalty
        step = np.linalg.solve(hessian, x.T @ (weight*(y-p)) - penalty @ beta)
        beta += step
        if np.max(np.abs(step)) < 1e-8:
            break
    return tuple(round(float(c), 6) for c in beta)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--model", type=Path, required=True)
    parser.add_argument("--manifest", type=Path, action="append", default=[])
    parser.add_argument("--gtdb", type=Path, required=True)
    parser.add_argument("--additional-gtdb", type=Path)
    args = parser.parse_args()
    reader = Capture(args.model)
    if reader.ranker is None:
        parser.error("install both whole-pair classifiers and the ranker beside the model")
    sources = [examples(path, "dev") for path in args.manifest]
    sources.append(gtdb_pairs(args.gtdb, "dev"))
    if args.additional_gtdb:
        sources.append(gtdb_pairs(args.additional_gtdb, "dev", archive=args.gtdb/"GTDB-1.zip"))
    records = ((image, latex(labels)) for image, labels in chain(*sources) if labels)
    reader.rows = []
    while batch := list(islice(records, 32)):
        images, reader.targets = zip(*batch)
        reader.read(images)
    print(f"{len(reader.rows)} alternatives, {sum(y for _, y, _ in reader.rows)} correct")
    print("BOOK_WEIGHTS =", fit(reader.rows))


if __name__ == "__main__":
    main()
