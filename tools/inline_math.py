"""CPU inference for short, single-line expressions. No training dependencies."""

import argparse
import json
import math
import os
from pathlib import Path
import re
import string

import numpy as np
from PIL import Image, ImageOps, ImageFilter

HEIGHT, WIDTH = 32, 128
# Match likelyMath() in inlinemathreader.cpp. This applies to the crop,
# independently of the confidence assigned to any individual reading.
MATH_THRESHOLD = .90
REVIEW_THRESHOLD = .55
# Fitted by calibrate_inline_math.py on the GTDB and IBEM development sets.
BOOK_WEIGHTS = (-2.575106, 0.873434, 2.568533, 2.174875, 0.804549, 1.122994, 0.316739)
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


GLYPH_SCHEMA = "yagf-glyph-v1:" + GLYPHS
PAIR_SCHEMA = "yagf-pair-v1:" + GLYPHS
CANDIDATE_SCHEMA = "yagf-candidates-v1:" + GLYPHS + ":" + ",".join(ROLES)
RANK_SCHEMA = "yagf-pair-rank-v1"
SUBSCRIPT_SCHEMA = "yagf-subscript-v1:" + GLYPHS
PAIR_BEAM = 24
PAIR_TEXT = re.compile(r"([a-zA-Z0-9]|\\[a-zA-Z]+) ?([_^])\{([a-zA-Z0-9]|\\[a-zA-Z]+)\}")
SYMBOLS = {latex_name: char for char, latex_name in COMMANDS.items()}


def fit_glyph(ink):
    """Fit one tight ink box into a centered square without stretching it."""
    h, w = ink.shape
    scale = 20 / max(h, w)
    w, h = max(1, round(w*scale)), max(1, round(h*scale))
    small = Image.fromarray(ink).resize((w, h), Image.Resampling.BILINEAR)
    result = np.zeros((24, 24), np.float32)
    y, x = (24-h)//2, (24-w)//2
    result[y:y+h, x:x+w] = np.asarray(small)/255
    return result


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


def separate_glyphs(image, threshold=85):
    """Split normalized ink into 8-connected components, merging dots and broken strokes."""
    ink = np.rint(image[0]*255).astype(np.uint8)
    mask = ink > threshold
    # Label horizontal runs. Adjacent runs sharing even one diagonal edge
    # belong to the same letter. Work on the small normalized input only.
    groups, previous = {}, []
    edges = np.diff(np.pad(mask, ((0, 0), (1, 1))), axis=1)
    for y, row in enumerate(edges):
        current = []
        for left, right in np.flatnonzero(row).reshape(-1, 2).tolist():
            runs = [(y, left, right)]
            for a, b in previous:
                if a <= right and b >= left:
                    other = groups[y-1, a]
                    if other is not runs:
                        runs.extend(other)
                        for j, x, _ in other:
                            groups[j, x] = runs
            groups[y, left] = runs
            current.append((left, right))
        previous = current
    boxes = []
    for runs in {id(v): v for v in groups.values()}.values():
        if sum(b-a for _, a, b in runs) < 3:
            continue
        top = min(y for y, _, _ in runs)
        bottom = max(y for y, _, _ in runs)+1
        left = min(a for _, a, _ in runs)
        right = max(b for _, _, b in runs)
        boxes.append([left, top, right, bottom, runs])
    if len(boxes) > 24:
        return []
    for part in sorted(boxes, key=lambda x: x[3]-x[1]):
        left, top, right, bottom, runs = part
        # A detached dot or a gap in a scanned stem should not add a token.
        for other in boxes:
            x, y, u, v, strokes = other
            if other is part or v-y < bottom-top:
                continue
            overlap = min(u, right)-max(x, left)
            gap = max(y-bottom, top-v)
            dotted = (0 <= y-bottom <= 6 and bottom-top <= 6 and
                      x-1 <= (left+right)/2 <= u+2 and right-left <= u-x+2)
            if dotted or (0 <= gap <= 2 and overlap >= .6*min(u-x, right-left)):
                other[:] = [min(x, left), min(y, top), max(u, right), max(v, bottom), runs+strokes]
                boxes.remove(part)
                break
    result = []
    for left, top, right, bottom, runs in sorted(boxes):
        if bottom-top < 5:
            continue
        crop = ink[top:bottom, left:right].copy()
        if np.count_nonzero(crop > threshold) > sum(b-a for _, a, b in runs):
            crop[crop > threshold] = 0
            for y, a, b in runs:
                crop[y-top, a-left:b-left] = ink[y, a:b]
        result.append(((left, top, right-left, bottom-top), fit_glyph(crop)))
    return result


def operand(char):
    return char.isalnum() or char in "∂∞"


def refine_expression(tokens, peaks, g, parts, image):
    """Align a sequence with separated glyphs only when their counts agree."""
    chars = [GLYPHS[(t-1)//3] for t in tokens]
    visible = [i for i, c in enumerate(chars) if c not in ".,"]
    # Tiny punctuation may be below the component cutoff.
    letters = [(b, p) for b, p in parts if GLYPHS[p.argmax()] not in ".," or p.max() < .8]
    if len(visible) != len(letters) or len(letters) < 2:
        return tokens
    result = list(tokens)
    for i, (_, p) in zip(visible, letters):
        winner = int(p.argmax())
        c = GLYPHS[winner]
        if (operand(chars[i]) and operand(c) and chars[i].lower() != c.lower() and
                p[winner] > .94 and p[winner] > g[peaks[i], (tokens[i]-1)//3+1]+.06):
            result[i] = token(c, ROLES[(tokens[i]-1) % 3])
    if image is None or any(c not in "0123456789()" or (t-1) % 3 for c, t in zip(chars, tokens)):
        return result
    # A decimal point can vanish in CTC. Require a small, isolated dot on
    # the common baseline in the actual gap between two confirmed digits.
    for i in range(len(tokens)-1):
        (x, y, w, h), a = letters[i]
        (u, v, _, height), b = letters[i+1]
        if (not chars[i].isdigit() or not chars[i+1].isdigit() or u-x-w < 3 or
                GLYPHS[a.argmax()] != chars[i] or GLYPHS[b.argmax()] != chars[i+1] or
                abs(y+h-v-height) > .14*h or abs(h-height) > .18*h):
            continue
        dy, dx = np.where(image[0, :, x+w:u] > .32)
        if len(dx) < 3 or dx.min() == 0 or dx.max() == u-x-w-1:
            continue
        if (max(np.ptp(dx), np.ptp(dy)) <= .24*h and dy.min() >= y+.72*h and
                y+.85*h <= dy.max()+1 <= y+1.12*h):
            result.insert(i+1, token("."))
            break
    return result


def refine_glyphs(tokens, peaks, g, parts):
    """Check isolated bases and scripts without changing the math/prose decision."""
    if len(parts) != 2 or not tokens:
        return tokens
    (x, y, w, h), (u, v, _, height) = (box for box, _ in parts)
    if h < 10 or height > 1.15*h or u < x+.55*w:
        return tokens
    offset = (v+height/2-y-h/2)/h
    if abs(offset) < .20 or abs(offset) > 1:
        return tokens
    role = 1 if offset > 0 else 2
    if (tokens[0]-1) % 3 or len(tokens) > 3:
        return tokens
    if len(tokens) == 3 and not all((t-1) % 3 == role for t in tokens[1:]):
        return tokens
    if len(tokens) == 2 and (tokens[1]-1) % 3 not in (0, role):
        return tokens
    result = []
    for i, (_, scores) in enumerate(parts):
        winner = int(scores.argmax())
        letter = GLYPHS[winner]
        if i >= len(tokens):
            if scores[winner] < .90 or not operand(letter):
                return tokens
            result.append(token(letter, ROLES[role]))
            continue
        previous = (tokens[i]-1)//3
        original = GLYPHS[previous]
        confidence = g[peaks[i], previous+1]
        # Similar upper and lower case shapes are ambiguous without line height.
        same_shape = original.lower() == letter.lower() and letter.lower() in "cosuvwxz"
        # A tall index almost as high as its base supports a short
        # lowercase letter. Do not infer case from shape alone.
        if i == 0 and letter.islower() and height >= .80*h and scores[winner] > .96:
            same_shape = False
        if (operand(letter) and not same_shape and scores[winner] >= .70
                and scores[winner] > confidence+.05):
            original = letter
        if not operand(original):
            return tokens
        result.append(token(original, ROLES[role if i else 0]))
    if (len(tokens) != 2 or (tokens[1]-1) % 3 == 0) and min(p.max() for _, p in parts) < .8:
        return tokens
    return result


def script_candidates(parts):
    """Find an unambiguous base and one candidate per script height."""
    if not 2 <= len(parts) <= 4:
        return
    base = 0 if len(parts) == 2 else max(range(len(parts)), key=lambda i: parts[i][0][3])
    x, y, w, h = parts[base][0]
    if h < 10:
        return
    candidates = {}
    for i, ((u, v, width, height), _) in enumerate(parts):
        if i == base:
            continue
        offset = (v+height/2-y-h/2)/h
        if not (x+.55*w <= u <= x+w+.48*h and .24 <= height/h <= 1.15 and .20 <= abs(offset) <= 1):
            continue
        role = 1 if offset > 0 else 2
        if role in candidates:
            # Fragments or a multiple-digit index cannot be read as one mark.
            candidates[role] = None
        else:
            candidates[role] = (base, i, [w/h, width/h, height/h, offset])
    for role, candidate in candidates.items():
        if candidate is not None:
            yield role, candidate


def script_case(body, candidate, ratio):
    """Distinguish cap height from x-height for similar silhouettes."""
    if body.isupper() or body.isdigit():
        if ratio >= .55:
            return candidate.upper()
        if ratio <= .46:
            return candidate.lower()
    elif body in "acemnorsuvwxz" and ratio <= .72:
        return candidate.lower()
    return None


def letter_baseline(char, top, height):
    """Estimate the writing line from a tight ink box, allowing for tails."""
    return top + height*(.70 if char in "gpqy" else 1.)


def read_script_run(tokens, parts):
    """Read several separated letters sharing one raised or lowered baseline."""
    if not (3 <= len(parts) <= 8 and 2 <= len(tokens) <= len(parts)):
        return None
    role = (tokens[1]-1) % 3
    if not role or (tokens[0]-1) % 3 or any((t-1) % 3 not in (0, role) for t in tokens[2:]):
        return None
    (x, y, w, h), base = parts[0]
    body = GLYPHS[(tokens[0]-1)//3]
    if h < 14 or not operand(body) or base[(tokens[0]-1)//3] < .8:
        return None
    ends, letters, scores = [], [], []
    right = x+w
    for (u, v, width, height), p in parts[1:]:
        offset = (v+height/2-y-h/2)/h
        if not (-.08*h <= u-right <= .38*h and .30*h <= height <= .82*h):
            return None
        if role == 1:
            if offset < .22 or v+height < y+1.10*h:
                return None
        elif offset > -.20 or v+height > y+.72*h:
            return None
        right = u+width
        c = GLYPHS[p.argmax()]
        ends.append(letter_baseline(c, v, height))
        score = float(p.max())
        if not c.isalnum():
            return None
        if c.lower() in "cosuvwxz":
            resolved = script_case(body, c, height/h)
            if resolved:
                score += float(p[GLYPHS.index(c.swapcase())])
                c = resolved
        # A slender stem in a lower-case word may be an l. Require
        # independent visual support and several preceding letters.
        if (c == "1" and score < .8 and p[GLYPHS.index("l")] >= .12 and
                width < .4*height and len(letters) >= 3 and all(k.islower() for k in letters)):
            c = "l"
            score += float(p[GLYPHS.index(c)])
        if score < .68:
            return None
        scores.append(score)
        letters.append(c)
    if max(ends)-min(ends) > .14*h or np.mean(scores) < .88:
        return None
    # Keep punctuation and operators when the sequence contains a full
    # expression instead of a single base followed by a script.
    if any(GLYPHS[(t-1)//3] in "=+-.,()[]/≤≥≠×" for t in tokens[1:]):
        return None
    result = [tokens[0]] + [token(c, ROLES[role]) for c in letters]
    return {"text": latex(result), "confidence": min(float(base.max()), float(np.mean(scores)))}


def prose_support(parts):
    """Check if a size difference is explained by ordinary Latin letter shapes."""
    if len(parts) != 2:
        return 0.
    (x, _, w, h), (u, _, _, height) = (box for box, _ in parts)
    if abs(h-height) < .14*max(h, height) or not x+w-.08*h <= u <= x+w+.32*h:
        return 0.
    # Ascenders and descenders change the center of the ink. Estimate
    # the common baseline and x-height before treating this as a script.
    lines = []
    support = 1.
    for (_, top, _, size), p in parts:
        c = GLYPHS[p.argmax()]
        if not c.isascii() or not c.isalpha() or c == "j":
            return 0.
        confidence = float(p.max())
        if c.lower() in "cosuvwxz":
            confidence += float(p[GLYPHS.index(c.swapcase())])
            c = c.lower()
        support = min(support, confidence)
        baseline = letter_baseline(c, top, size)
        xheight = size*(.68 if c.isupper() or c in "bdfghiklpqy" else 1.)
        lines.append((baseline, xheight))
    (y1, a), (y2, b) = lines
    if .82 <= a/b <= 1.22 and abs(y1-y2) <= .14*max(a,b):
        return support
    return 0.


def check_pair(tokens, parts, pairs):
    """Revisit attached letters only. Return a reading and its limiting evidence."""
    if not pairs or len(tokens) != 2 or (tokens[0]-1) % 3:
        return tokens, 1.
    role = (tokens[1]-1) % 3
    if role not in pairs:
        return tokens, 1.
    (base, index, layout), scores = pairs[role]
    result = list(tokens)
    support = 1.
    for i, part in enumerate((base, index)):
        p = scores[i]
        detail = parts[part][1]
        top = int(p.argmax())
        old = (tokens[i]-1)//3
        original, candidate = GLYPHS[old], GLYPHS[top]
        if not operand(original) or not operand(candidate):
            continue
        if i and scores[0].max() < .75:
            continue
        # Fitting letters independently into squares removes relative size.
        # Only use height if both classifiers agree on the shape.
        letter = GLYPHS[detail.argmax()]
        if (not i and original.isupper() and original.lower() in "cosuvwxz" and
                original.lower() == letter.lower() == candidate.lower() and
                layout[2] >= .90 and scores[1, (tokens[1]-1)//3] >= .85):
            # With a tall index as high as the base, the base itself is
            # likely at x-height. A capital with a normal script is taller.
            index_char = GLYPHS[(tokens[1]-1)//3]
            lower = GLYPHS.index(original.lower())
            if ((index_char.isupper() or index_char.isdigit() or index_char in "bdfhiklt") and
                    detail[lower] >= .50 and p[lower]+p[old] >= .90):
                result[0] = token(original.lower())
                support = min(support, float(p[lower]+p[old]))
                continue
        if i and candidate.lower() in "cosuvwxz" and letter.lower() == candidate.lower():
            body = GLYPHS[(result[0]-1)//3]
            resolved = script_case(body, candidate, layout[2])
            shape_score = float(p[top] + p[GLYPHS.index(candidate.swapcase())])
            if resolved and shape_score >= .55 and (original.lower() == candidate.lower() or detail.max() >= .80):
                result[i] = token(resolved, ROLES[role])
                if result[i] != tokens[i]:
                    support = min(support, shape_score)
                continue
        # Latin and Greek letters can be nearly identical. When both prior
        # readings use the same alphabet, switching needs corroboration or
        # an exceptionally clear joint reading.
        if (original.isalpha() and candidate.isalpha() and letter.isalpha() and
                original.isascii() == letter.isascii() != candidate.isascii() and
                detail[top] < .10 and p[top] < .98):
            continue
        if top == old or (detail[old] > .95 and original.lower() != candidate.lower()):
            continue
        if ((p[top] >= .90 and p[old] < .05) or
                (p[top] >= .65 and detail[top] >= .80 and p[old] < .15)):
            result[i] = token(candidate, ROLES[role if i else 0])
            support = min(support, float(p[top]))
    return result, support


def missing_dot(tokens, pairs, stem):
    """Verify a short subscript against both the pair reader and an undotted i."""
    if not pairs or stem < .75 or 1 not in pairs or len(tokens) != 2:
        return False
    (base, mark, layout), scores = pairs[1]
    body, index = (GLYPHS[(t-1)//3] for t in tokens)
    if ((tokens[0]-1) % 3 or (tokens[1]-1) % 3 != 1 or index not in "1ltuv" or
            base != 0 or mark != 1 or not body.isalpha()):
        return False
    _, width, height, offset = layout
    limit = .56 if body.isupper() or body in "bdfhklt" else .78
    if not (.30 <= height <= limit and .35 <= width/height <= .85 and offset >= .33):
        return False
    # A real digit is generally taller. Respect clear pair evidence for it
    # even when the sequence network is unsure about a damaged character.
    return (scores[0, GLYPHS.index(body)] >= .9 and scores[1, GLYPHS.index("i")] >= .10
            and scores[1, GLYPHS.index(index)] < .25)


def decode(glyphs, roles, parts=(), image=None, pair=None, stem=0.):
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
    if len(parts) == 2 and selected[-1] < .95 and missing_dot(tokens, pair, stem):
        return [{"text": latex([tokens[0], token("i", "sub")]), "stem": True,
                 "confidence": min(float(selected[0]), stem)},
                {"text": latex(tokens), "confidence": confidence}]
    if pair is not None:
        run = read_script_run(tokens, parts)
        if run:
            return [run]
    # Two baseline glyphs also benefit from an independent letter check.
    # Leave vertical placement to the pair analysis if it finds an offset.
    if len(parts) > 2 or (len(parts) == len(tokens) == 2 and
                          all((t-1) % 3 == 0 for t in tokens) and
                          abs(parts[0][0][1]-parts[1][0][1]) <= 2 and
                          abs(parts[0][0][3]-parts[1][0][3]) <= 3):
        corrected = refine_expression(tokens, peaks, g, parts, image)
        if corrected != tokens:
            return [{"text": latex(corrected), "confidence": confidence}]
    refined = refine_glyphs(tokens, peaks, g, parts)
    if pair and len(parts) == 2 and len(refined) == 1 and (refined[0]-1) % 3 == 0:
        # The sequence can miss a clearly detached mark at the edge.
        role, ((_, _, layout), votes) = next(iter(pair.items()))
        c = GLYPHS[votes[1].argmax()]
        if (operand(GLYPHS[(refined[0]-1)//3]) and operand(c) and abs(layout[3]) >= .28 and layout[2] <= .82 and
                votes[0, (refined[0]-1)//3] >= .92 and votes[1].max() >= .97):
            return [{"text": latex([*refined, token(c, ROLES[role])]),
                     "confidence": min(confidence, float(votes[1].max()))}]
    checked, support = check_pair(refined, parts, pair)
    if checked != refined:
        # Keep the pre-check reading available for independent book evidence.
        previous, best = refined, checked
        score = min(confidence, support)
    elif refined != tokens:
        previous, best = tokens, refined
        score = max(confidence, min(float(p[(t-1)//3]) for t, (_, p) in zip(refined, parts)))
    else:
        previous = None
    if previous is not None:
        readings = [{"text": latex(best), "confidence": score}]
        if len(previous) == 2 and previous[1] == best[1]:
            readings.append({"text": latex(previous), "confidence": confidence, "alternate": "base"})
        elif (len(previous) == 2 and previous[0] == best[0] and
              (previous[1]-1) % 3 == (best[1]-1) % 3 == 1):
            readings.append({"text": latex(previous), "confidence": confidence})
        return readings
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


def scan_variants(image):
    """Retry slight registration, width and ink weight changes on copies only."""
    original = Image.fromarray(np.rint(image[0]*255).astype(np.uint8))
    for scale, offset, weight in ((.85, 1, .30), (1.15, 0, 0), (1., 1, -.21), (.95, 1, 0)):
        ink = original
        if weight:
            kernel = ImageFilter.MaxFilter(3) if weight > 0 else ImageFilter.MinFilter(3)
            ink = Image.blend(ink, ink.filter(kernel), abs(weight))
        if image[0, :, int((WIDTH-offset)/scale):].any():
            continue
        if scale != 1:
            ink = ink.resize((round(WIDTH*scale), HEIGHT), Image.Resampling.BILINEAR)
        canvas = Image.new("L", (WIDTH, HEIGHT))
        canvas.paste(ink, (offset, 0))
        yield np.asarray(canvas, dtype=np.float32)[None]/255


def displaced_relation(image, result):
    """Look for a lowered digit after an apparent relation, as in 2 ε₀."""
    if result["math"] < .97 or not result["readings"]:
        return None
    first = result["readings"][0]
    if first["confidence"] >= .75 or first.get("stem"):
        return None
    match = re.fullmatch(r"([0-9])\\(?:in|leq|geq) (?:_\{([0-9])\}|([0-9]))", first["text"])
    if not match:
        return None
    # Faint bridges can connect all three symbols. Check the darker cores
    # on the original crop before trying any changes to contrast.
    for level in (85, 120, 150):
        parts = separate_glyphs(image, level)
        if len(parts) != 3:
            continue
        (x, y, w, h), (u, v, a, b), (left, top, _, height) = (box for box, _ in parts)
        baseline = y+h
        if (h >= 12 and x+w <= u and u+a <= left and
                max(u-x-w, left-u-a) <= .35*h and abs(v+b-baseline) <= .15*h and
                .4*h <= b <= h and .35*h <= height <= .85*h and
                top+height >= baseline+.15*h and top+height/2 >= max(y+.75*h, v+b/2+.10*h)):
            return match[1], match[2] or match[3]
    return None


def verify_relation(result, digits, retries):
    """Require two matching readings preserving both digits and a single script."""
    candidates = []
    for retry in retries:
        if retry["math"] < MATH_THRESHOLD or not retry["readings"]:
            continue
        first = retry["readings"][0]
        text = first["text"]
        if first.get("stem") or not text.startswith(digits[0]):
            continue
        pair = parse_pair(text[1:])
        if pair and pair[0].isalpha() and pair[1:] == (digits[1], 1):
            candidates.append(first)
    if len(candidates) < 2 or len({c["text"] for c in candidates}) != 1:
        return result
    best = max(candidates, key=lambda c: c["confidence"])
    if best["confidence"] < REVIEW_THRESHOLD:
        return result
    proposal = {"text": best["text"], "confidence": min(.90, best["confidence"]), "corroborated": True}
    old = [r for r in result["readings"] if r["text"] != best["text"]]
    return {**result, "readings": [proposal, *old[:4]]}


def contrast_variants(image):
    """Keep distinct contrast views only. Binary ink may not change at all."""
    seen = {image.tobytes()}
    for gain, center in ((3, .40), (3, .45), (4, .45), (4, .50)):
        variant = np.clip(gain*(image-center)+.5, 0, 1)
        key = variant.tobytes()
        if key not in seen:
            seen.add(key)
            yield variant


def consensus(original, retries):
    """Require corroboration before changing a reading. Keep the original context gate."""
    if original["math"] < MATH_THRESHOLD:
        return original
    totals = {}
    choices = {}
    for i, out in enumerate([original, *retries]):
        # A distorted copy may corroborate the original text at a lower
        # score. Only a view passing the full gate can propose different text.
        if not out["readings"] or out["math"] < .80:
            continue
        best = out["readings"][0]
        text = best["text"]
        if out["math"] < MATH_THRESHOLD and (
                not original["readings"] or text != original["readings"][0]["text"]):
            continue
        totals[text] = totals.get(text, 0.) + best["confidence"]*(1 if i else 1.4)
        choices.setdefault(text, []).append(out["readings"])
    if totals:
        winner = choices[max(totals, key=totals.get)]
        if len(winner) >= 2:
            return {"math": original["math"], "readings": winner[0]}
    return original


def touching_pair(image):
    """Look for a faint ink bridge between a body and a raised or lowered mark."""
    original = separate_glyphs(image)
    if len(original) != 1:
        return None
    x, y, w, h = original[0][0]
    if w < .6*h or h < 12:
        return None
    for level in (128, 146, 164):
        parts = separate_glyphs(image, threshold=level)
        if len(parts) != 2:
            continue
        (a, b, _, height), (c, d, width, size) = (box for box, _ in parts)
        # Reject broken pieces of the body and edge noise. The two
        # components must account for the original ink extent.
        if (height < .58*h or size < .24*h or a > x+2 or c+width < x+w-2 or
                min(b, d) > y+2 or max(b+height, d+size) < y+h-2):
            continue
        for role, (_, _, layout) in script_candidates(parts):
            return role, layout, [ink for _, ink in parts]
    return None


def candidate_image(image):
    """Keep connected and detached ink together. Supply aspect ratio separately."""
    y, x = np.where(image[0] > .2)
    if not len(x):
        return None
    ink = image[0, y.min():y.max()+1, x.min():x.max()+1]
    h, w = ink.shape
    if min(h, w) < 4 or w > 64:
        return None
    patch = Image.fromarray(ink).resize((40, 32), Image.Resampling.BILINEAR)
    return np.asarray(patch)[None], w/28


def parse_pair(text):
    match = PAIR_TEXT.fullmatch(text)
    if not match:
        return None
    body, position, index = match.groups()
    body, index = (SYMBOLS.get(c[1:]) if c.startswith("\\") else c for c in (body, index))
    if body and index and operand(body) and operand(index):
        return body, index, 1 if position == "_" else 2
    return None


def edge_fragment(image):
    """A narrow cut-off stroke beyond the script can look like a comma."""
    parts = separate_glyphs(image)
    if len(parts) != 2 or not list(script_candidates(parts)):
        return None
    (_, top, _, height), (x, _, w, _) = [box for box, _ in parts]
    end = x+w
    y, u = np.where(image[0, :, end:] > .32)
    if (len(u) < 2 or len(u) > .016*height**2 or u.min() < .15*height or
            np.ptp(u)+1 > .10*height or np.ptp(y)+1 > .23*height):
        return None
    # A complete dot or comma is wider, or has a tail below the baseline.
    if np.ptp(y) < 2 or np.ptp(u) >= np.ptp(y) or y.max() >= top+height:
        return None
    clean = image.copy()
    clean[0, :, end:] = 0.
    return clean


def prefer_pair(original, previous, proposal, scores, evidence, repeats, retained):
    """Keep local glyph evidence when the printed pair is ambiguous."""
    body, mark, role = proposal
    a, b, position = scores
    if position < .98:
        return False
    if original[:2] == proposal[:2]:
        # Position changes need a corresponding above/below measurement.
        return role in evidence and previous < .85 and min(a, b) > .9
    if original[2] != role or (original[0] != body and original[1] != mark):
        return False
    changed = int(original[0] == body)
    old, new = original[changed], proposal[changed]
    score = scores[changed]
    if min(a, b) < .44:
        return False
    if not changed and retained >= 3 and old.lower() == new.lower() and role in evidence:
        return False
    if role in evidence:
        detail, joint, layout = evidence[role]
        old_id, new_id = GLYPHS.index(old), GLYPHS.index(new)
        local, pair = detail[changed], joint[changed]
        # Size is more reliable than an isolated silhouette for case.
        if changed and old.lower() == new.lower() and old.lower() in "cosuvwxz":
            if script_case(body, new, layout[2]) == old:
                return False
        if min(local[old_id], pair[old_id]) >= .4 or pair[old_id] >= .90:
            return False
        if pair[new_id] >= .75 and score >= .57 and (previous < .94 or score >= .98):
            return True
        if local[new_id] < .05 and pair[new_id] < .05 and retained >= 2:
            return False
        if not changed and max(local[new_id], pair[new_id]) < .4 and repeats < 2 and score < .95:
            return False
    if retained >= 3 and min(a, b) < .96:
        return False
    if not old.isascii() and repeats < 2:
        return False
    if repeats and score >= .68 and previous < .90 and (repeats >= 2 or score >= previous):
        return True
    if old.lower() == new.lower() and old.isalpha() and not changed and previous >= .75:
        return False
    return previous < .80 and min(a, b) >= max(.78, previous+.12)


def recover_pair(result, votes, retries, evidence):
    """Recover a missing mark only with independent support in the scan."""
    base, mark, positions = votes
    role = int(positions.argmax())
    body = GLYPHS[base.argmax()]
    if (result["math"] < .98 or not role or positions[role] < .98 or
            not operand(body) or base.max() < .75):
        return result
    readings = result["readings"]
    if readings and readings[0]["text"] != body:
        return result
    k = int(mark.argmax())
    confidence = float(min(base.max(), mark[k]))
    if readings:
        if role not in evidence:
            return result
        detail, joint, _ = evidence[role]
        # A fragment from an opposite script can distract the whole-crop
        # model. Check its runners-up against both isolated classifiers.
        local = int(joint[1].argmax())
        if (joint[1][local] >= .95 and detail[1][local] >= .75 and mark[local] >= .05):
            k = local
        elif mark[k] < .55 or joint[1][k] < .87 or max(detail[1][k], mark[k]) < .75:
            return result
        confidence = float(min(base.max(), joint[1][k], max(mark[k], detail[1][k])))
    if not operand(GLYPHS[k]):
        return result
    text = latex([token(body), token(GLYPHS[k], ROLES[role])])
    if not readings and (confidence < .9 or not any(
            out["math"] >= .95 and out["readings"] and out["readings"][0]["text"] == text
            and not out["readings"][0].get("stem") for out in retries)):
        return result
    return {**result, "readings": [{"text": text, "confidence": min(.92, confidence)}, *readings]}


def rank_pairs(result, votes, retries, evidence):
    """Combine the intact crop with independent sequence/segmentation readings."""
    readings = result["readings"]
    if result["math"] < MATH_THRESHOLD or (readings and readings[0].get("stem")):
        return result
    if not readings or len(readings[0]["text"]) == 1:
        return recover_pair(result, votes, retries, evidence)
    first = readings[0]
    original = parse_pair(first["text"])
    base, mark, positions = votes
    role = int(positions.argmax())
    if not role or positions[role] < .85:
        return result
    body, index = GLYPHS[base.argmax()], GLYPHS[mark.argmax()]
    if not operand(body) or not operand(index):
        return result
    if not original:
        return result
    candidates = {}

    def offer(a, b, score):
        if not operand(a) or not operand(b):
            return
        text = latex([token(a), token(b, ROLES[role])])
        candidates[text] = max(candidates.get(text, 0.), float(score))

    confidence = float(min(base.max(), mark.max(), positions[role]))
    offer(body, index, confidence)
    old_body, old_mark, old_role = original
    if old_role != role and (old_body, old_mark) != (body, index):
        return result
    # A clipped index need not invalidate a clearly recognized base.
    if old_role == role:
        for i in np.argsort(mark)[-3:]:
            if mark[i] >= .08:
                offer(old_body, GLYPHS[i], mark[i])
        for i in np.argsort(base)[-2:]:
            if base[i] >= .12:
                offer(GLYPHS[i], old_mark, base[i])
        if role in evidence:
            detail, joint, _ = evidence[role]
            for i in (0, 1):
                merged = (detail[i]+joint[i])*.5
                k = merged.argmax()
                if merged[k] >= .4:
                    offer(old_body if i else GLYPHS[k], GLYPHS[k] if i else old_mark, merged[k])
    proposal = body, index, role
    repeats = retained = 0
    for other in retries:
        if other["math"] < MATH_THRESHOLD or not other["readings"]:
            continue
        reading = other["readings"][0]
        retained += reading["text"] == first["text"]
        pair = parse_pair(reading["text"])
        if pair and pair[2] == role and not reading.get("stem"):
            repeats += pair == proposal
            a, b, _ = pair
            if a == body or b == index:
                offer(a, b, min(reading["confidence"], base[GLYPHS.index(a)]+mark[GLYPHS.index(b)])*.85)

    top = first["text"]
    prediction = latex([token(body), token(index, ROLES[role])])
    if top != prediction and prefer_pair(original, first["confidence"], proposal,
                                          (base.max(), mark.max(), positions[role]), evidence, repeats, retained):
        top = prediction
    # Replacements may be proposed for review, never treated as an
    # independently confirmed, high-confidence edit by YAGF.
    ranked = [] if top == first["text"] else [{"text": top, "confidence": min(.92, confidence)}]
    primary = parse_pair(top)
    seen = {top} if ranked else set()
    for entry in readings + [{"text": t, "confidence": min(.84, s)}
                             for t, s in sorted(candidates.items(), key=lambda item: -item[1])]:
        if entry["text"] in seen:
            continue
        if ranked:
            alt = parse_pair(entry["text"])
            if not primary or not alt or alt[2] != primary[2] or (alt[0] != primary[0] and alt[1] != primary[1]):
                continue
            if alt[0] != primary[0]:
                entry = {**entry, "alternate": "base"}
        ranked.append(entry)
        seen.add(entry["text"])
        if len(ranked) == 5:
            break
    return {**result, "readings": ranked}


def resolve_glyph_hint(result, hint, votes, focused, evidence, subscript):
    """Supply the other letter from the current crop, never from another pair."""
    if "?" not in hint:
        return hint
    if (len(hint) != 3 or hint[1] not in "_^" or hint.count("?") != 1 or
            result["math"] < .98 or not result["readings"]):
        return ""
    first = result["readings"][0]
    pair = parse_pair(first["text"])
    role = 1 if hint[1] == "_" else 2
    slot = int(hint[0] == "?")
    glyph = hint[2*slot]
    if (glyph not in GLYPHS or not operand(glyph) or first.get("stem") or
            min(votes[2][role], focused[2][role]) < .90):
        return ""
    if pair:
        if pair[2] != role or first["confidence"] >= .95:
            return ""
        other = pair[1-slot]
    elif slot and len(first["text"]) == 1 and operand(first["text"]):
        other = first["text"]
    else:
        return ""
    local = [votes[slot], focused[slot]]
    if role in evidence:
        detail, joint, _ = evidence[role]
        local.extend((detail[slot], joint[slot]))
    if slot and role == 1 and subscript is not None:
        local.append(subscript)
    if max(d[GLYPHS.index(glyph)] for d in local) < .10:
        return ""
    return hint.replace("?", other)


def hinted_pair(result, votes, focused, hint):
    """Recover a missing mark for review if the book and both visual models agree."""
    readings = result["readings"]
    if (len(hint) != 3 or hint[1] not in "_^" or result["math"] < .98 or
            any(c not in GLYPHS or not operand(c) for c in hint[::2]) or
            (readings and (readings[0]["text"] != hint[0] or readings[0].get("stem")))):
        return result
    role = 1 if hint[1] == "_" else 2
    for base, mark, position in (votes, focused):
        if (position[role] < .95 or base[GLYPHS.index(hint[0])] < .70 or
                mark[GLYPHS.index(hint[2])] < .30):
            return result
    text = latex([token(hint[0]), token(hint[2], ROLES[role])])
    return {**result, "readings": [{"text": text, "confidence": .80},
                                   *(r for r in readings if r["text"] != text)][:5]}


def matching_retries(retries, pair):
    for r in retries:
        if r["math"] >= MATH_THRESHOLD and r["readings"]:
            first = r["readings"][0]
            if not first.get("stem") and parse_pair(first["text"]) == pair:
                yield first


def retry_count(retries, pair):
    return sum(1 for _ in matching_retries(retries, pair))


def verify_placement(result, votes, retries, evidence, focused, subscript=None):
    """Recheck a missing or displaced script against independent measurements."""
    readings = result["readings"]
    if not readings or readings[0].get("stem") or result["math"] < .98:
        return result
    text = readings[0]["text"]
    pair = parse_pair(text)
    if not pair and (len(text) != 1 or not operand(text)):
        return result
    base = pair[0] if pair else text
    role = int(votes[2].argmax())
    if not role or min(votes[2][role], focused[2][role]) < .98 or (pair and role == pair[2]):
        return result
    detail, joint, _ = evidence.get(role, (None, None, None))
    mark = int(focused[1].argmax())
    if not pair:
        local = int(joint[1].argmax()) if joint is not None else None
        if min(votes[0].max(), focused[0].max()) < .9:
            # A neighboring stroke may confuse both whole-pair classifiers.
            # Verify each glyph on its own before accepting a weaker base.
            if role != 1 or subscript is None or local is None or base not in GLYPHS:
                return result
            k = GLYPHS.index(base)
            if (min(votes[0][k], focused[0][k]) < .55 or min(detail[0][k], joint[0][k]) < .90 or
                    joint[1][local] < .98 or detail[1][local] < .80 or subscript[local] < .20):
                return result
        agreed = (role == 1 and subscript is not None and
                  min(subscript[mark], votes[1][mark], focused[1][mark]) >= .9 and
                  (joint is None or joint[1].max() < .90 or local == mark))
        if any(GLYPHS[model[0].argmax()] != base for model in (votes, focused)):
            # A clipped pair can be ambiguous in case. Keep the sequence
            # reader's base only if two retries and its isolated ink agree.
            if (not agreed or joint is None or joint[0][GLYPHS.index(base)] < .25 or
                    any(GLYPHS[m[0].argmax()].lower() != base.lower() for m in (votes, focused)) or
                    retry_count(retries, (base, GLYPHS[mark], role)) < 2):
                return result
        if not agreed:
            if local is None:
                return result
            if joint[1][local] >= .98 and detail[1][local] >= .8:
                mark = local
            elif (votes[1][mark] < .65 or focused[1][mark] < .75 or
                  (joint[1].max() > .75 and mark != local)):
                return result
    else:
        # A role disagreement needs two matching retries. Keep the same
        # base, and require measured ink for a simultaneous change of mark.
        if readings[0]["confidence"] >= .85:
            return result
        if GLYPHS[mark] != pair[1] and (detail is None or
                min(detail[1][mark], joint[1][mark], votes[1][mark], focused[1][mark]) < .90):
            return result
        if retry_count(retries, (base, GLYPHS[mark], role)) < 2:
            return result
    if not operand(GLYPHS[mark]):
        return result
    proposal = latex([token(base), token(GLYPHS[mark], ROLES[role])])
    return {**result, "readings": [{"text": proposal, "confidence": .80},
                                   *(r for r in readings if r["text"] != proposal)][:5]}


def missing_alternatives(result, votes, focused, evidence, subscript):
    """Keep the original base first. Offer measured marks for book review."""
    readings = result["readings"]
    if (subscript is None or not readings or readings[0].get("stem") or
            result["math"] < .98 or 1 not in evidence or min(votes[2][1], focused[2][1]) < .98):
        return result
    base = readings[0]["text"]
    if (len(base) != 1 or base not in GLYPHS or not operand(base) or
            min(votes[0][GLYPHS.index(base)], focused[0][GLYPHS.index(base)]) < .55):
        return result
    detail, joint, _ = evidence[1]
    marks = np.stack((votes[1], focused[1], subscript, detail[1], joint[1]))
    # Use the second strongest vote. A lone confident guess cannot seed
    # a later book correction, even if it is the specialist's top choice.
    scores = np.partition(marks, -2, axis=0)[-2]
    options = readings[:5]
    for k in np.argsort(-scores, kind="stable"):
        if scores[k] < .12 or len(options) >= 5:
            break
        if not operand(GLYPHS[k]) or max(subscript[k], votes[1][k], focused[1][k]) < .10:
            continue
        text = latex([token(base), token(GLYPHS[k], "sub")])
        if all(r["text"] != text for r in options):
            options.append({"text": text, "confidence": min(.84, float(scores[k]))})
    return {**result, "readings": options}


def widen_pairs(labels, pair, variants, distributions):
    """Keep 24 possibilities internally. Vary only the base or the mark."""
    body, mark, role = pair
    for candidate in variants:
        if len(labels) >= PAIR_BEAM:
            return
        if (candidate and candidate[2] == role and
                (candidate[0] == body or candidate[1] == mark)):
            labels.setdefault(candidate, .20)
    # Interleave changes to both slots so that a less certain base cannot
    # crowd out every alternate mark. Use the best evidence from any view.
    by_slot = []
    for slot, sources in enumerate(distributions):
        support = np.maximum.reduce(sources)
        choices = []
        for i in np.argsort(-support, kind="stable"):
            if support[i] <= 0:
                break
            char = GLYPHS[i]
            if char != pair[slot] and operand(char):
                choices.append(((body, char, role) if slot else (char, mark, role), min(.25, float(support[i]))))
            if len(choices) >= PAIR_BEAM:
                break
        by_slot.append(choices)
    for rank in range(max(map(len, by_slot))):
        for choices in reversed(by_slot):
            if len(labels) >= PAIR_BEAM:
                return
            if rank < len(choices):
                key, confidence = choices[rank]
                labels.setdefault(key, confidence)


def candidate_features(result, votes, retries, evidence, focused, hint="", subscript=None):
    """Score only single pairs. Never replace both glyphs or switch script roles."""
    readings = result["readings"]
    if (result["math"] < MATH_THRESHOLD or not readings or readings[0].get("stem") or
            not (pair := parse_pair(readings[0]["text"]))):
        return []
    body, mark, role = pair
    labels = {}
    for row in readings:
        choice = parse_pair(row["text"])
        if choice and choice[2] == role and (choice[0] == body or choice[1] == mark):
            labels.setdefault(choice, row["confidence"])
    details = evidence.get(role)
    if details:
        local, joint, layout = details
    else:
        local = joint = np.zeros((2, len(GLYPHS)), np.float32)
        layout = (0., 0., 0., 0.)
    if (len(hint) == 3 and hint[1] == "_^"[role-1] and
            hint[0] in GLYPHS and hint[2] in GLYPHS and operand(hint[0]) and operand(hint[2])):
        labels.setdefault((hint[0], hint[2], role), .65)
    for i, dist in enumerate(votes[:2]):
        for probabilities_ in (dist, focused[i], joint[i], local[i]):
            k = int(probabilities_.argmax())
            if probabilities_[k] >= .28 and operand(GLYPHS[k]):
                labels.setdefault((body if i else GLYPHS[k], GLYPHS[k] if i else mark, role), .25)
    variants = [parse_pair(r["readings"][0]["text"]) for r in retries
                if r["math"] >= MATH_THRESHOLD and r["readings"] and not r["readings"][0].get("stem")]
    sources = [[votes[i], focused[i], joint[i], local[i]] for i in range(2)]
    if role == 1 and subscript is not None:
        sources[1].append(subscript)
    widen_pairs(labels, pair, variants, sources)
    rows = []
    for choice, confidence in labels.items():
        a, b, _ = choice
        if a != body and b != mark:
            continue
        supported = hint == a+"_^"[role-1]+b
        vector = [choice == pair, confidence, readings[0]["confidence"], result["math"],
                  votes[2][role], details is not None, len(variants)/4, variants.count(choice)/4,
                  supported, bool(hint), focused[2][role], *layout]
        for i, c in enumerate((a, b)):
            k = GLYPHS.index(c)
            vector.extend([c == pair[i], c.isdigit(), c.isupper(), c.isascii(),
                           sum(v is not None and v[i] == c for v in variants)/4])
            for dist in (votes[i], focused[i], joint[i], local[i]):
                vector.extend([dist[k], dist.max(), dist[k] == dist.max()])
        rows.append((choice, vector))
    return rows


def promotion_threshold(pair, choice, votes, retries, evidence, focused, hint, confidence):
    """Return a minimum ranker score, or infinity if a change is unsafe."""
    a, b, role = choice
    supported = hint == a+"_^"[role-1]+b
    if supported:
        return .70
    if confidence >= .90:
        return np.inf
    change = int(a == pair[0])
    index = GLYPHS.index((a, b)[change])
    # The whole-crop models share a training lineage. For a raised
    # character, also require a vote from a separately segmented glyph.
    visual = False
    if role in evidence:
        detail, joint, _ = evidence[role]
        visual = max(detail[change][index], joint[change][index]) >= .75
    old, new = pair[change], (a, b)[change]
    whole = min(votes[change][index], focused[change][index])
    repeats = retry_count(retries, choice)
    # Case alone is particularly ambiguous on a small subscript. A digit
    # must not turn into a similarly shaped letter on a single model vote.
    if old.isdigit() and new.isalpha() and not repeats:
        return np.inf
    if not change and old.isalpha() != new.isalpha():
        return np.inf
    if role in evidence:
        if (not change and old.lower() == new.lower() and not repeats and
                retry_count(retries, pair) >= 3 and
                joint[0][index] < .85):
            return np.inf
        if change and old.lower() == new.lower() and not repeats and whole < .98:
            return np.inf
        # A clipped tail on a Greek letter can look like a Latin capital
        # in both whole-crop models. Protect the intact segmented reading.
        if joint[change][GLYPHS.index(old)] >= .90 and not (repeats and whole >= .95):
            return np.inf
        if change and new.isalpha() and not (visual or repeats):
            return np.inf
    if role == 1 and whole >= .70:
        return .75
    return .93 if visual else np.inf


def subscript_scores(pair, rows, scores, subscript, votes, focused, evidence):
    """Combine the index-only reader with the full pair and the isolated mark."""
    if (subscript is None or pair[2] != 1 or min(votes[2][1], focused[2][1]) < .95):
        return scores, None
    mark = int(subscript.argmax())
    old = GLYPHS.index(pair[1])
    if (mark == old or subscript[mark] < .65 or subscript[old] > .1 or
            min(votes[1][mark], focused[1][mark]) < .35):
        return scores, None
    # Full-pair classifiers can share the same case error on tiny letters.
    # Let the normal height and retry checks decide these.
    if pair[1].lower() == GLYPHS[mark].lower():
        return scores, None
    if 1 in evidence:
        detail, joint, _ = evidence[1]
        # An isolated shape can be ambiguous across alphabets (e.g. x and
        # chi). Require all context views and a credible joint runner-up.
        if (max(detail[1][old], joint[1][old]) >= .50 and
                (joint[1][mark] < .30 or joint[1][old] >= .70 or
                 min(votes[1][mark], focused[1][mark]) < .55 or
                 max(votes[1][old], focused[1][old]) > .05)):
            return scores, None
    elif min(votes[1][mark], focused[1][mark]) < .50:
        return scores, None
    if pair[1].isdigit() and GLYPHS[mark].isalpha() and (
            1 not in evidence or joint[1][mark] < .65 or joint[1][old] > .1):
        return scores, None
    for j, ((base, index, _), _) in enumerate(rows):
        if base == pair[0] and index == GLYPHS[mark]:
            if scores[j] < .40:
                break
            boosted = scores.copy()
            boosted[j] = max(scores[j], .20*scores[j] + .80*subscript[mark])
            return boosted, j
    return scores, None


def corroborated_pair(pair, votes, retries, evidence, focused, subscript):
    """Resolve a split vote only with measured placement and an independent reading."""
    body, mark, role = pair
    if role not in evidence or min(votes[2][role], focused[2][role]) < .95:
        return None
    detail, joint, layout = evidence[role]
    base, index = GLYPHS.index(body), GLYPHS.index(mark)
    a, b = (int(p.argmax()) for p in joint)
    new_body, new_mark = GLYPHS[a], GLYPHS[b]
    # The two whole-crop models are related. Require the separate glyph-pair
    # model to agree with both, and the specialist for a lowered mark.
    readers = [votes[1], focused[1]]
    if role == 1:
        if subscript is None:
            return None
        readers.append(subscript)
    if (mark.isalpha() and new_mark.isalnum() and new_mark.lower() != mark.lower() and
            joint[1][b] >= .70 and detail[1][index] < .85 and joint[0][base] >= .30 and
            all(p.argmax() == b and p[b] >= .25 for p in readers)):
        return (body, new_mark, role), float(joint[1][b])

    # A cap-height index provides a scale reference for a disputed base
    # (e.g. r versus Gamma). Require the same pair on a second view.
    if (body.islower() and new_body.isupper() and new_body.lower() != body.lower() and
            (mark.isdigit() or mark.isupper()) and .45 <= layout[2] <= .78 and
            joint[0][a] >= .60 and joint[1][index] >= .95 and
            min(votes[1][index], focused[1][index]) >= .85 and
            max(votes[0][base], focused[0][base]) < .85 and
            retry_count(retries, (new_body, mark, role))):
        return (new_body, mark, role), float(joint[0][a])

    # Normalizing an isolated glyph loses the distinction between c and C.
    # Only use relative height for shapes which differ mainly in size.
    if (body.isupper() and mark in "cosuvwxz" and new_mark == mark and
            script_case(body, mark, layout[2]) == mark.upper()):
        choice = body, mark.upper(), role
        matching = list(matching_retries(retries, choice))
        if len(matching) >= 2:
            return choice, max(r["confidence"] for r in matching)
    return None


def choose_candidate(result, rows, scores, votes, retries, evidence, focused, hint, subscript=None):
    """Keep the original on disagreement. Cap new proposals below auto-edit confidence."""
    if len(rows) < 2:
        return result
    scores, supported = subscript_scores(rows[0][0], rows, scores, subscript, votes, focused, evidence)
    order = np.argsort(-scores, kind="stable")
    winner = order[0]
    confidence = result["readings"][0]["confidence"]
    threshold = promotion_threshold(rows[0][0], rows[winner][0], votes, retries, evidence,
                                    focused, hint, confidence)
    if winner == supported and not hint:
        if confidence < .80:
            threshold = .70
        elif (confidence < .95 and 1 in evidence and
              rows[winner][0][1].isascii() != rows[0][0][1].isascii()):
            _, joint, _ = evidence[1]
            mark = GLYPHS.index(rows[winner][0][1])
            if joint[1][mark] >= .30 and scores[0] < .20:
                threshold = .75
    promote = (winner != 0 and result["math"] >= .98 and scores[winner]-scores[order[1]] >= .30 and
               scores[winner] >= threshold)
    corroborated = None
    if not promote:
        winner = 0
        if not hint and result["math"] >= .98 and confidence < .90:
            proposal = corroborated_pair(rows[0][0], votes, retries, evidence, focused, subscript)
            if proposal and proposal[1] >= REVIEW_THRESHOLD:
                winner = next((k for k, (p, _) in enumerate(rows) if p == proposal[0]), 0)
                if winner:
                    corroborated = min(.90, proposal[1])
    selected = rows[winner][0]
    existing = {r["text"]: r for r in result["readings"]}
    ranked = []
    # A speculative tail may fill empty slots but should not displace
    # existing alternatives with independent evidence.
    prior = {}
    for r in existing.values():
        pair = parse_pair(r["text"])
        if pair and (pair[0].isalpha() == selected[0].isalpha() or r["confidence"] >= REVIEW_THRESHOLD):
            prior[pair] = r["confidence"]
    alternatives = sorted(order, key=lambda k: max(scores[k], .60*prior.get(rows[k][0], 0)), reverse=True)
    for k in dict.fromkeys([winner, 0, *alternatives]):
        a, b, role = rows[k][0]
        if a != selected[0] and b != selected[1]:
            continue
        text = latex([token(a), token(b, ROLES[role])])
        entry = dict(existing.get(text, {}))
        if k == winner and corroborated is not None:
            entry = {"text": text, "confidence": corroborated, "corroborated": True}
        elif k == winner and promote:
            entry = {"text": text, "confidence": min(.92, float(scores[k]))}
        elif not entry:
            if scores[k] < .01 and hint != a+"_^"[role-1]+b:
                continue
            entry = {"text": text, "confidence": min(.84, float(scores[k]))}
        if a != selected[0]:
            entry["alternate"] = "base"
        else:
            entry.pop("alternate", None)
        ranked.append(entry)
        if len(ranked) == 5:
            break
    return {**result, "readings": ranked}


def book_features(result, entry, votes, retries, evidence, focused, subscript):
    """Measure an alternative for review if the book confirms its changed glyph."""
    first = result["readings"][0]
    pair = parse_pair(entry["text"])
    if (result["math"] < MATH_THRESHOLD or not pair or first.get("stem") or entry.get("stem")):
        return None
    role = pair[2]
    if min(votes[2][role], focused[2][role]) < .90:
        return None
    original = parse_pair(first["text"])
    if original:
        if original[2] != role or sum(a != b for a, b in zip(original, pair)) != 1:
            return None
        changed = int(original[0] == pair[0])
    elif first["text"] == pair[0]:
        changed = 1
    else:
        return None

    def support(slot):
        k = GLYPHS.index(pair[slot])
        values = [votes[slot][k], focused[slot][k]]
        if role in evidence:
            detail, joint, _ = evidence[role]
            values.extend((detail[slot][k], joint[slot][k]))
        if slot and role == 1 and subscript is not None:
            values.append(subscript[k])
        return sorted(values, reverse=True)

    best, second = support(changed)[:2]
    return (1., entry["confidence"], best, second, support(1-changed)[1],
            1.-first["confidence"], bool(retry_count(retries, pair)))


def book_confidence(features):
    # Conditional on an independent book match. Never overwrite the raw
    # score, change the ordering or use this value for automatic editing.
    logit = sum(float(x)*w for x, w in zip(features, BOOK_WEIGHTS, strict=True))
    return 1. / (1. + math.exp(-logit))


DETAIL_LABELS = string.ascii_letters + string.digits + "'*+-.,"


def validate_detail(model):
    if model.get_modelmeta().custom_metadata_map.get("labels") != " ".join(DETAIL_LABELS):
        raise ValueError("incompatible detail classifier")


def read_details(model, parts):
    pixels = np.stack([part[1] for part in parts])[:, None]
    scores, = model.run(None, {"ink": pixels})
    return [(DETAIL_LABELS[p.argmax()], float(p.max())) for p in scores]


def visual_choice(model, image, result):
    """Check one glyph in an otherwise fixed hypothesis against two ink thresholds."""
    entries = result["readings"]
    if not entries or result["math"] < .98 or entries[0].get("stem"):
        return
    first = entries[0]
    text = first["text"]
    pair = parse_pair(text)
    call = re.fullmatch(r"([a-zA-Z])\(([zxZL])\)", text)
    if not call and not pair and text not in ("Z", "L", "x", "z"):
        return
    if pair and (first["confidence"] > .985 or len(entries) < 2):
        return
    votes = []
    for threshold in (85, 115):
        parts = separate_glyphs(image, threshold)
        if pair:
            if len(parts) != 2 or not any(role == pair[2] for role, _ in script_candidates(parts)):
                return
            (base, a), (mark, b) = read_details(model, parts)
            if base != pair[0] or a < .90 or not mark.isalnum() or mark == pair[1]:
                return
            proposed = latex([token(base), token(mark, ROLES[pair[2]])])
            # Stay within the decoder's actual candidates. A dot can merge
            # with a thin stem at small sizes, so use two contrast cuts.
            if b < (.60 if mark == "i" and pair[1] in "tl" else .93):
                return
            if pair[1].isdigit() and mark.isdigit() and first["confidence"] >= .95:
                return
            if not any(r["text"] == proposed and r["confidence"] >= .20 for r in entries[1:]):
                return
        else:
            if call:
                if len(parts) != 4 or any(w > .52*h or h < 17 for (_, _, w, h), _ in (parts[1], parts[3])):
                    return
                (base, a), (mark, b) = read_details(model, [parts[0], parts[2]])
                if base != call[1] or a < .94:
                    return
                old = call[2]
                proposed = base + "(" + mark + ")"
            else:
                if len(parts) != 1:
                    return
                (mark, b), = read_details(model, parts)
                old, proposed = text, mark
            # A normalized crop has lost its original point size. Only a
            # distinctive lowercase shape can overturn a capital Z.
            if old + mark == "Zz":
                if b < .998:
                    return
            elif b < .985 or old + mark not in ("xz", "zx", "ZL", "LZ"):
                return
        votes.append((proposed, b))
    if votes[0][0] != votes[1][0]:
        return
    chosen = {"text": votes[0][0], "confidence": min(.92, votes[0][1], votes[1][1])}
    result["readings"] = [chosen, *(r for r in entries if r["text"] != chosen["text"])][:5]


class Reader:
    def __init__(self, path, *, training_ranker=False):
        import onnxruntime as ort
        options = ort.SessionOptions()
        options.intra_op_num_threads = 2
        options.inter_op_num_threads = 1
        self.session = ort.InferenceSession(str(path), options, providers=["CPUExecutionProvider"])
        metadata = self.session.get_modelmeta().custom_metadata_map
        schema = metadata.get("schema")
        self.glyphs = metadata.get("glyph_schema") == GLYPH_SCHEMA
        self.pairs = metadata.get("pair_schema") == PAIR_SCHEMA
        if "pair_schema" in metadata and (not self.glyphs or not self.pairs):
            raise ValueError("incompatible inline pair classifier")
        if (schema not in (SCHEMA, LEGACY_SCHEMA) or
                ("glyph_schema" in metadata and (not self.glyphs or schema != SCHEMA))):
            raise ValueError("incompatible inline math model")
        detail = Path(path).with_name("inline-detail.onnx")
        self.detail = None
        if self.pairs and not training_ranker and detail.is_file():
            self.detail = ort.InferenceSession(str(detail), options, providers=["CPUExecutionProvider"])
            validate_detail(self.detail)
        verifier = Path(path).with_name("inline-script-stem.onnx")
        self.stems = None
        if self.pairs and verifier.is_file():
            self.stems = ort.InferenceSession(str(verifier), options, providers=["CPUExecutionProvider"])
        candidate = Path(path).with_name("inline-candidates.onnx")
        self.candidates = None
        if self.pairs and candidate.is_file():
            self.candidates = ort.InferenceSession(str(candidate), options, providers=["CPUExecutionProvider"])
            if self.candidates.get_modelmeta().custom_metadata_map.get("candidate_schema") != CANDIDATE_SCHEMA:
                raise ValueError("incompatible inline candidate classifier")
        ranker = Path(path).with_name("inline-ranker.onnx")
        focus = Path(path).with_name("inline-focus.onnx")
        self.ranker = self.focus = self.subscript = None
        if self.candidates and focus.is_file() and (ranker.is_file() or training_ranker):
            self.focus = ort.InferenceSession(str(focus), options, providers=["CPUExecutionProvider"])
            if self.focus.get_modelmeta().custom_metadata_map.get("candidate_schema") != CANDIDATE_SCHEMA:
                raise ValueError("incompatible focused inline classifier")
        if self.focus and not training_ranker:
            self.ranker = ort.InferenceSession(str(ranker), options, providers=["CPUExecutionProvider"])
            if self.ranker.get_modelmeta().custom_metadata_map.get("rank_schema") != RANK_SCHEMA:
                raise ValueError("incompatible inline candidate ranker")
        subscript = Path(path).with_name("inline-subscript.onnx")
        if self.ranker and subscript.is_file():
            self.subscript = ort.InferenceSession(str(subscript), options, providers=["CPUExecutionProvider"])
            if self.subscript.get_modelmeta().custom_metadata_map.get("subscript_schema") != SUBSCRIPT_SCHEMA:
                raise ValueError("incompatible inline subscript classifier")

    def read(self, pixels, hints=None):
        evidence = []
        results = self._pass(pixels, evidence) if self.pairs and self.candidates is not None else self._pass(pixels)
        if not self.glyphs:
            return results
        retries = []
        indices = []
        for i, (image, result) in enumerate(zip(pixels, results, strict=True)):
            if result["math"] < MATH_THRESHOLD:
                continue
            if result["readings"] and result["readings"][0]["confidence"] >= .94:
                continue
            for variant in scan_variants(image):
                retries.append(variant)
                indices.append(i)
        groups = [[] for _ in results]
        for start in range(0, len(retries), 32):
            # The stem verifier measures the original ink. A retry that
            # artificially narrows a glyph must not manufacture a missing dot.
            variants = self._pass(retries[start:start+32])
            for i, out in zip(indices[start:start+32], variants, strict=True):
                if (out["readings"] and out["readings"][0].get("stem") and
                        not (results[i]["readings"] and results[i]["readings"][0].get("stem"))):
                    out["readings"] = out["readings"][1:]
                groups[i].append(out)
        chosen = [consensus(out, group) for out, group in zip(results, groups, strict=True)]
        if self.pairs:
            self._verify_touching(pixels, results, chosen)
            if self.candidates is not None:
                self._candidates(pixels, chosen, groups, evidence, hints)
                for i, result in enumerate(chosen):
                    if hints and hints[i]:
                        continue
                    digits = displaced_relation(pixels[i], result)
                    if digits:
                        variants = list(contrast_variants(pixels[i]))
                        if len(variants) >= 2:
                            chosen[i] = verify_relation(result, digits, self._pass(variants))
            if self.detail is not None:
                for i, result in enumerate(chosen):
                    if not hints or not hints[i]:
                        visual_choice(self.detail, pixels[i], result)
        return chosen

    def _candidates(self, pixels, chosen, groups, evidence, hints):
        rows, clipped = [], []
        for i, (image, result) in enumerate(zip(pixels, chosen, strict=True)):
            if result["math"] < MATH_THRESHOLD:
                continue
            first = result["readings"][0] if result["readings"] else {"text": ""}
            if first.get("stem"):
                continue
            text = first["text"]
            if text.endswith(",") and first["confidence"] < .94 and parse_pair(text[:-1]):
                clean = edge_fragment(image)
                if clean is not None:
                    clipped.append((i, clean))
                continue
            if text and not parse_pair(text) and not (len(text) == 1 and operand(text)):
                continue
            crop = candidate_image(image)
            if crop is not None:
                rows.append((i, *crop))
        if clipped:
            outputs = self._pass([clean for _, clean in clipped])
            for (i, _), other in zip(clipped, outputs, strict=True):
                first = chosen[i]["readings"][0]
                if (other["math"] >= .98 and other["readings"] and
                        other["readings"][0]["text"] == first["text"][:-1] and
                        other["readings"][0]["confidence"] >= .80):
                    chosen[i] = {**chosen[i], "readings": [{**first, "text": first["text"][:-1]}, first]}
        if not rows:
            return
        indices, ink, widths = zip(*rows)
        inputs = {"image": np.stack(ink), "width": np.asarray(widths, np.float32)[:, None]}
        predictions = self.candidates.run(["base", "index", "role"], inputs)
        focused = list(map(probabilities, self.focus.run(["base", "index", "role"], inputs))) if self.focus else None
        subscripts = {}
        if self.subscript is not None:
            # Only score likely lowered marks. Never vote on a superscript.
            lower = np.flatnonzero(predictions[2].argmax(axis=1) == 1)
            if len(lower):
                batch = {key: value[lower] for key, value in inputs.items()}
                scores = probabilities(self.subscript.run(["subscript"], batch)[0])
                subscripts = dict(zip(lower, scores, strict=True))
        cases = []
        for j, (i, *votes) in enumerate(zip(indices, *map(probabilities, predictions), strict=True)):
            chosen[i] = rank_pairs(chosen[i], votes, groups[i], evidence[i])
            if focused is not None:
                cases.append((i, votes, groups[i], evidence[i], [d[j] for d in focused], subscripts.get(j)))
        self._rank(chosen, cases, hints)
        if self.ranker is not None:
            for i, *context in cases:
                for entry in chosen[i]["readings"][1:]:
                    features = book_features(chosen[i], entry, *context)
                    if features is not None:
                        entry["book_confidence"] = book_confidence(features)

    def _rank(self, chosen, cases, hints):
        if self.ranker is None:
            return
        groups, inputs = [], []
        for i, votes, retries, evidence, focused, subscript in cases:
            hint = resolve_glyph_hint(chosen[i], hints[i], votes, focused, evidence, subscript) if hints else ""
            complete = hinted_pair(chosen[i], votes, focused, hint)
            if complete is chosen[i]:
                complete = verify_placement(chosen[i], votes, retries, evidence, focused, subscript)
            if complete is not chosen[i]:
                chosen[i] = complete
                continue
            if chosen[i]["readings"] and len(chosen[i]["readings"][0]["text"]) == 1:
                chosen[i] = missing_alternatives(chosen[i], votes, focused, evidence, subscript)
                continue
            rows = candidate_features(chosen[i], votes, retries, evidence, focused, hint, subscript)
            if len(rows) > 1:
                groups.append((i, rows, len(inputs), (votes, retries, evidence, focused, hint, subscript)))
                inputs.extend(features for _, features in rows)
        if not inputs:
            return
        scores = self.ranker.run(["score"], {"features": np.asarray(inputs, np.float32)})[0]
        for i, rows, start, context in groups:
            chosen[i] = choose_candidate(chosen[i], rows, scores[start:start+len(rows)], *context)

    def _verify_touching(self, pixels, original, chosen):
        """Check disagreements on touching scripts without boosting confidence."""
        cases = []
        for i, (before, after) in enumerate(zip(original, chosen, strict=True)):
            if (before["math"] < .98 or before is after or not before["readings"] or
                    not after["readings"]):
                continue
            text = before["readings"][0]["text"]
            if text == after["readings"][0]["text"] or not ("_{" in text or "^{" in text):
                continue
            split = touching_pair(pixels[i])
            if split:
                cases.append((i, *split))
        if not cases:
            return
        indices, roles, layouts, marks = zip(*cases)
        ink = np.asarray(marks, np.float32)[:, :, None]
        inputs = {"image": np.stack([pixels[i] for i in indices]),
                  "detail_ink": ink.reshape(-1, 1, 24, 24), "pair_ink": ink,
                  "pair_layout": np.asarray(layouts, np.float32)}
        details, joint = self.session.run(["detail_symbols", "pair_symbols"], inputs)
        for i, role, single, pair in zip(indices, roles, probabilities(details).reshape(joint.shape),
                                         probabilities(joint), strict=True):
            if (min(single.max(1).min(), pair.max(1).min()) < .93 or
                    not np.array_equal(single.argmax(1), pair.argmax(1))):
                continue
            body, mark = (GLYPHS[k] for k in pair.argmax(1))
            if (operand(body) and operand(mark) and
                    latex([token(body), token(mark, ROLES[role])]) == original[i]["readings"][0]["text"]):
                chosen[i] = original[i]

    def _pass(self, pixels, evidence=None):
        inputs = {"image": np.stack(pixels)}
        names = ["glyphs", "roles", "context"]
        groups = [separate_glyphs(image) for image in pixels] if self.glyphs else []
        if self.glyphs:
            pieces = [ink for group in groups if len(group) >= 2 for _, ink in group]
            inputs["detail_ink"] = np.stack(pieces or [np.zeros((24, 24), np.float32)])[:, None]
            names.append("detail_symbols")
        pair_scores = [{} for _ in pixels]
        owners = []
        if self.pairs:
            boxes, layouts = [], []
            for j, group in enumerate(groups):
                for role, (base, index, features) in script_candidates(group):
                    boxes.append([group[base][1], group[index][1]])
                    layouts.append(features)
                    owners.append((j, role, (base, index, features)))
            inputs["pair_ink"] = np.asarray(boxes or [np.zeros((2, 24, 24), np.float32)], np.float32)[:, :, None]
            inputs["pair_layout"] = np.asarray(layouts or [[0]*4], np.float32)
            names.append("pair_symbols")
        glyphs, roles, context, *extra = self.session.run(names, inputs)
        stems = [0.] * len(pixels)
        if self.stems is not None:
            indices = [j for j, role, _ in owners if role == 1 and len(groups[j]) == 2]
            if indices:
                ink = np.stack([groups[j][1][1] for j in indices])[:, None]
                votes = probabilities(self.stems.run(["stem"], {"ink": ink})[0])
                for j, score in zip(indices, votes, strict=True):
                    stems[j] = float(score[1])
        if owners:
            for (j, role, candidate), scores in zip(owners, probabilities(extra[1]), strict=True):
                pair_scores[j][role] = candidate, scores
        if self.glyphs:
            scores = iter(probabilities(extra[0]))
            parts = [[(b, next(scores)) for b, _ in group] if len(group) >= 2 else [] for group in groups]
        else:
            parts = [()] * len(pixels)
        results = []
        for g, r, p, pieces, image, pairs, stem in zip(
                glyphs, roles, probabilities(context)[:, 1], parts, pixels, pair_scores, stems, strict=True):
            if evidence is not None:
                evidence.append({role: ((pieces[a][1], pieces[b][1]), joint, layout)
                                 for role, ((a, b, layout), joint) in pairs.items()})
            prose = prose_support(pieces) if self.pairs else 0.
            if prose >= .80:
                results.append({"math": min(float(p), 1.-prose), "readings": []})
                continue
            readings = decode(g, r, pieces, image, pairs if self.pairs else None, stem if p >= .98 else 0.)
            results.append({"math": float(p), "readings": readings})
        return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("model", type=Path)
    parser.add_argument("images", type=Path, nargs="+")
    args = parser.parse_args()
    reader = Reader(args.model)
    hints = json.loads(os.environ.get("YAGF_INLINE_PAIR_HINTS", "{}"))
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
            context = [hints.get(str(i), "") for i in positions]
            for index, result in zip(positions, reader.read(batch, context), strict=True):
                results[index] = result
    print(json.dumps(results, allow_nan=False))


if __name__ == "__main__":
    main()
