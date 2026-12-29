"""CPU inference for short, single-line expressions. No training dependencies."""

import argparse
import json
from pathlib import Path
import string

import numpy as np
from PIL import Image, ImageOps

HEIGHT, WIDTH = 32, 128
ROLES = ("base", "sub", "sup")
COMMANDS = dict(zip("αβγδεθλμπρστφωΔΓΛΣΩ∂∈≤≥≠×∞",
                    "alpha beta gamma delta epsilon theta lambda mu pi rho sigma tau phi omega Delta Gamma Lambda Sigma Omega partial in leq geq neq times infty".split(), strict=True))
LEGACY_GLYPHS = string.ascii_letters + string.digits + "()+-=,./[]" + "".join(COMMANDS)
# Append new classes so v1 token IDs and their learned projections stay valid.
COMMANDS.update(zip("ζηικνξυχψΞΠΥΦΨΘ",
                    "zeta eta iota kappa nu xi upsilon chi psi Xi Pi Upsilon Phi Psi Theta".split(), strict=True))
GLYPHS = string.ascii_letters + string.digits + "()+-=,./[]" + "".join(COMMANDS)
# TeX uses ordinary Latin glyphs for these visually identical letters.
ALIASES = dict(zip("ΑΒΕΖΗΙΚΜΝΟΡΤΧο", "ABEZHIKMNOPTXo", strict=True))
LEGACY_SCHEMA = "yagf-inline-v1:" + LEGACY_GLYPHS + ":" + ",".join(ROLES)
SCHEMA = "yagf-inline-v2:" + GLYPHS + ":" + ",".join(ROLES)


def prepare(image):
    """Normalize a copy of the ink, preserving aspect ratio and script offsets."""
    gray = ImageOps.autocontrast(image.convert("L"))
    bounds = gray.point(lambda v: 255 if v < 190 else 0).getbbox()
    if not bounds or gray.getextrema()[0] == gray.getextrema()[1]:
        raise ValueError("empty crop")
    ink = gray.crop(bounds)
    scale = min((HEIGHT-4)/ink.height, (WIDTH-4)/ink.width)
    if scale*ink.height < 12:
        raise ValueError("expression too long")
    w, h = max(1, round(ink.width*scale)), round(ink.height*scale)
    pixels = np.zeros((1, HEIGHT, WIDTH), dtype=np.float32)
    y = (HEIGHT-h)//2
    pixels[0, y:y+h, 2:2+w] = 1 - np.asarray(ink.resize((w, h), Image.Resampling.BILINEAR))/255
    return pixels


def token(char, role="base"):
    # Zero is the CTC blank. Role is the fastest-changing dimension.
    return 1 + len(ROLES)*GLYPHS.index(ALIASES.get(char, char)) + ROLES.index(role)


def latex(tokens):
    result = ""
    previous = 0
    for value in tokens:
        glyph, role = divmod(int(value)-1, len(ROLES))
        char = GLYPHS[glyph]
        if role and (not result or char in "()[]=,"):
            return ""
        if role != previous:
            if previous:
                result += "}"
            if role:
                result += "_{" if role == 1 else "^{"
        if char in COMMANDS:
            result += "\\" + COMMANDS[char] + " "
        else:
            result += char
        previous = role
    if previous:
        result += "}"
    return result.strip().replace(" }", "}").replace(" (", "(")


def probabilities(logits):
    exp = np.exp(logits - logits.max(axis=-1, keepdims=True))
    return exp / exp.sum(axis=-1, keepdims=True)


def decode(glyphs, roles):
    """Collapse identical CTC runs, retaining alternatives for independent book checks."""
    g, r = probabilities(glyphs), probabilities(roles)
    joint = (g[:, 1:, None] * r[:, None, :]).reshape(len(g), -1)
    scores = np.concatenate((g[:, :1], joint), axis=1)
    path = scores.argmax(1)
    tokens, peaks = [], []
    for t, value in enumerate(path):
        if not value:
            continue
        if t and value == path[t-1]:
            if scores[t, value] > scores[peaks[-1], value]:
                peaks[-1] = t
        else:
            tokens.append(value)
            peaks.append(t)
    if not tokens or len(tokens) > 24 or not latex(tokens):
        return []
    selected = scores[peaks, tokens]
    confidence = float(np.exp(np.log(selected).mean()))
    readings = [{"text": latex(tokens), "confidence": confidence}]
    for i in np.argsort(selected):
        if (tokens[i]-1) % 3 != 1:
            continue
        other = np.argsort(g[peaks[i], 1:])[-2]
        substitute = token(GLYPHS[other], "sub")
        ratio = scores[peaks[i], substitute] / selected[i]
        if ratio >= .15:
            alt = tokens.copy()
            alt[i] = substitute
            if latex(alt):
                readings.append({"text": latex(alt), "confidence": confidence * float(ratio)**(1/len(tokens))})
                break
    # A book can independently check the body of an isolated scripted letter.
    # Preserve the script exactly, including its vertical position.
    if len(tokens) == 2 and (tokens[0]-1) % 3 == 0 and (tokens[1]-1) % 3:
        first = GLYPHS[(tokens[0]-1)//3]
        other = GLYPHS[np.argsort(g[peaks[0], 1:])[-2]]
        ratio = scores[peaks[0], token(other)] / selected[0]
        if first.isalpha() and other.isalpha() and ratio >= .15:
            readings.append({"text": latex([token(other), tokens[1]]), "alternate": "base",
                             "confidence": confidence * float(ratio)**.5})
    return readings


class Reader:
    def __init__(self, path):
        import onnxruntime as ort
        options = ort.SessionOptions()
        options.intra_op_num_threads = 2
        options.inter_op_num_threads = 1
        self.session = ort.InferenceSession(str(path), options, providers=["CPUExecutionProvider"])
        schema = self.session.get_modelmeta().custom_metadata_map.get("schema")
        if schema not in (SCHEMA, LEGACY_SCHEMA):
            raise ValueError("incompatible inline math model")

    def read(self, pixels):
        glyphs, roles, context = self.session.run(["glyphs", "roles", "context"], {"image": np.stack(pixels)})
        return [{"math": float(p), "readings": decode(g, r)}
                for g, r, p in zip(glyphs, roles, probabilities(context)[:, 1], strict=True)]


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("model", type=Path)
    parser.add_argument("images", type=Path, nargs="+")
    args = parser.parse_args()
    reader = Reader(args.model)
    results = [None] * len(args.images)
    for start in range(0, len(results), 32):
        batch, positions = [], []
        for index in range(start, min(start+32, len(results))):
            with Image.open(args.images[index]) as image:
                try:
                    batch.append(prepare(image))
                except ValueError:
                    continue
                positions.append(index)
        if batch:
            for index, result in zip(positions, reader.read(batch), strict=True):
                results[index] = result
    print(json.dumps(results, allow_nan=False))


if __name__ == "__main__":
    main()
