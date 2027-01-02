"""Read YAGF formula crops with FastIMR and a local-only Rapid LaTeX fallback."""

import argparse
import base64
from contextlib import nullcontext
from functools import partial
import hashlib
from importlib.metadata import PackageNotFoundError, version
from inspect import signature
import json
import os
from pathlib import Path
import re
import sys
import time

import numpy as np
from PIL import Image, ImageOps


def readers_for(reader, inline, spelling=False, *, display_only=False):
    """Keep the book-aware script pass independent of spelling proposals."""
    if display_only:
        # A proposed page band may still be prose. Never let a general
        # line reader or the local retry turn it into a math block.
        return {"display": reader(mode="display")}
    try:
        expressions = reader(mode="expression")
    except ValueError:
        # FastIMR 0.5.0 has neither the expression nor the script mode.
        expressions = None
    if not inline:
        readers = {mode: reader(mode=mode) for mode in ("multiline", "display")}
        if expressions:
            readers["expression"] = expressions
        readers.update({mode: reader(mode=mode) for mode in ("scientific", "line")})
        return readers
    readers = ({"expression": expressions} if expressions else
               {"scientific": reader(mode="scientific")})
    if not spelling:
        readers["inline"] = reader(mode="script" if expressions else "inline")
    return readers


PAIR = re.compile(r"(?:[a-zA-Z0-9]|\\[a-zA-Z]+)\s*[_^]\{(?:[a-zA-Z0-9]|\\[a-zA-Z]+)\}[.,]?")
# A short call or list can be several glyphs wide without being a line
# expression. Require complete arguments rather than accepting arbitrary text.
_INDEX = r"(?:[_^]\{[a-zA-Z0-9]\})?"
_ARG = r"[a-zA-Z0-9]" + _INDEX
_VAR = r"[a-zA-Z]" + _INDEX
_CALL = re.compile(rf"[a-zA-Z]{{1,2}}{_INDEX}\({_ARG}(?:,{_ARG})?\)[.,]?")
_LIST = re.compile(rf"{_VAR}(?:,{_VAR}){{1,2}}")
# The older line readers can silently flatten notation outside their vocabulary.
EXTENDED = re.compile(r"\\mathbb\{|_\{\\mathcal\{|\\sim\b|[/:;]|[_^]\{\\(?:infty|ast)\}|\\\w*arrow\b")


def trusted_script(reading, crop):
    # A math score describes the crop, not the correctness of its transcription.
    # A short-script network can read an entire arrow as a minus sign.
    if crop.width > 3 * crop.height or reading.math_score < .90:
        return False
    text = reading.latex
    if PAIR.fullmatch(text):
        return reading.confidence >= .70
    return (crop.width <= 1.8 * crop.height and reading.confidence >= .90
            and text.count("(") == text.count(")") and text.count("[") == text.count("]"))


def compact_notation(reading, crop):
    """Allow a few wider, complete forms only when the math gate is strong."""
    if reading.math_score < .98 or reading.confidence < .80 or crop.width > 5 * crop.height:
        return False
    text = reading.latex
    if not _CALL.fullmatch(text):
        return bool(_LIST.fullmatch(text))
    # A lowercase letter without an ascender or descender should be
    # appreciably shorter than its parentheses. Avoid guessing the case.
    if text[0] in "acemnorsuvwxz" and text[1] == "(":
        ink = ImageOps.invert(crop).point(lambda v: 255 if v > 65 else 0)
        columns, _ = ink.getprojection()
        if 0 in columns:
            box = ink.crop((0, 0, columns.index(0), crop.height)).getbbox()
            if box and box[3]-box[1] > .7 * crop.height:
                return False
    return True


_STYLED = re.compile(r"\\math(?:bb|cal|frak|scr|bf)\{([a-zA-Z]+)\}")


def same_styled_notation(text, plain):
    """Keep mathematical alphabets when both readers agree on the characters."""
    compact = "".join(text.split())
    # Rapid sometimes encloses the font command in a second pair of braces.
    compact = re.sub(r"(?<![_^])\{(" + _STYLED.pattern + r")\}", r"\1", compact)
    stripped, count = _STYLED.subn(r"\1", compact)
    return count > 0 and stripped == plain


def book_choice(reading, hint):
    """The book can corroborate an actual candidate, never supply new text."""
    if isinstance(hint, dict):
        mark = hint.get("mark")
        original = re.fullmatch(r"([a-zA-Z])([_^])\{([a-zA-Z0-9])\}", reading.latex)
        if (not isinstance(mark, str) or not re.fullmatch(r"[_^][a-zA-Z0-9]", mark)
                or not original or original[2] != mark[0] or reading.math_score < .98
                or original[3].isdigit() or original[3].lower() == mark[1].lower()):
            return None
        # A shape-only match cannot change the base or overturn a clear
        # first choice. Require an independently competitive alternative.
        target = original[1] + mark[0] + "{" + mark[1] + "}"
        if reading.confidence < .70:
            for choice in reading.alternatives:
                if choice.latex == target and choice.confidence >= max(.50, reading.confidence-.08):
                    return choice
        return None
    if (not isinstance(hint, str) or not re.fullmatch(r"[a-zA-Z][_^][a-zA-Z0-9]", hint)
            or reading.math_score < .98 or reading.confidence >= .70):
        return None
    target = hint[:2] + "{" + hint[2] + "}"
    if not PAIR.fullmatch(reading.latex) or reading.latex[-1] in ".,":
        return None
    for choice in (reading, *reading.alternatives):
        if choice.latex == target and choice.confidence >= .50:
            return choice
    return None


class SpatialRetry:
    """Optional second opinion for short, uncertain inline predictions."""

    def __init__(self, factory):
        self.factory = factory
        self.reader = None
        self.remaining = 3

    def check(self, reading, crop, deadline, fallback_text=""):
        if (not self.remaining or reading.math_score < .98 or not .35 <= reading.confidence < .90
                or crop.width > 6 * crop.height or deadline - time.monotonic() < (3 if self.reader else 7)):
            return None
        text = reading.latex
        if not (PAIR.fullmatch(text) or _CALL.fullmatch(text) or _LIST.fullmatch(text)):
            return None
        # Skip the expensive decoder if Rapid already confirms the first choice.
        if ("".join(fallback_text.split()) == "".join(text.split())
                or same_styled_notation(fallback_text, text)):
            return None
        self.remaining -= 1
        try:
            if self.reader is None:
                self.reader = self.factory(mode="spatial", single_pass=True)
            if deadline - time.monotonic() < 3:
                return None
            try:
                from math_ocr import crop_deadline
            except ImportError:
                crop_deadline = nullcontext
            limit = min(5, deadline - time.monotonic())
            if limit <= 0:
                return None
            with crop_deadline(limit):
                result = self.reader.recognize(crop)
        except Exception as error:
            # The spatial extension and its separately installed weights are optional.
            self.remaining = 0
            print(f"FastIMR spatial verification unavailable: {error}", file=sys.stderr)
            return None
        if not result or not .93 <= result.confidence <= 1:
            return None
        # The second reader must independently reproduce a complete proposal.
        compact = "".join(result.latex.split())
        for choice in (reading, *reading.alternatives):
            candidate = choice.latex
            if ((choice is reading or choice.confidence >= .60) and
                    (PAIR.fullmatch(candidate) or _CALL.fullmatch(candidate) or _LIST.fullmatch(candidate))
                    and (compact == "".join(candidate.split()) or same_styled_notation(result.latex, candidate))):
                return result
        return None


def fallback(path, boxes, entries, pending, deadline, masks=None, start=0):
    """Retry only unresolved ink. No remote service or invented confidence."""
    if not pending or time.monotonic() >= deadline:
        return
    try:
        from math_ocr import recognize as rapid
    except ImportError:
        return  # A standalone FastIMR environment may lack Rapid LaTeX.
    try:
        options = {"exclusions": [masks.get(start+i, ()) for i in pending]} if masks else {}
        readings = rapid(path, [boxes[i] for i in pending],
                         time_budget=deadline-time.monotonic(), crop_timeout=8, **options)
    except Exception as error:
        print(f"Rapid LaTeX unavailable: {error}", file=sys.stderr)
        return
    for i, reading in zip(pending, readings, strict=True):
        if reading.get("text"):
            entries[i].update(text=reading["text"], mode="rapid-latex-ocr")
        elif reading.get("error"):
            entries[i]["error"] = reading["error"]


def source_crops(directory, start, originals, deadline):
    """Only accept the exact 2x crops supplied by the page renderer."""
    details = {}
    if directory:
        for i, original in originals.items():
            if time.monotonic() >= deadline:
                break
            try:
                with Image.open(directory / f"detail-{start+i}.png") as crop:
                    if crop.size == (2*original.width, 2*original.height):
                        details[i] = crop.convert("L")
            except OSError:
                continue
    return details


_MAX_PROFILE = 8 * 1024 * 1024


def _book_data(directory, source, page):
    """Resolve a document or a member of exactly one indexed image volume."""
    path = directory / (source + ".json")
    if path.is_file():
        if path.stat().st_size > _MAX_PROFILE:
            raise ValueError("Book profile is too large")
        data = json.loads(path.read_text(encoding="utf-8"))
        if data["source_sha256"] != source or data["version"] != 1:
            raise ValueError("Wrong book or profile version")
        return data, page

    match = None
    for path in directory.glob("images-*.json"):
        if not path.is_file() or path.stat().st_size > _MAX_PROFILE:
            continue
        payload = path.read_bytes()
        if source.encode("ascii") not in payload:
            continue
        data = json.loads(payload)
        images = data["images"]
        if (data["version"] != 2 or not isinstance(images, list)
                or not all(isinstance(s, str) and re.fullmatch("[0-9a-f]{64}", s) for s in images)
                or images != sorted(set(images))):
            raise ValueError("Invalid image book inventory")
        if source not in images:
            continue
        digest = hashlib.sha256("".join(images).encode("ascii")).hexdigest()
        if path.name != "images-" + digest + ".json":
            raise ValueError("Changed image book inventory")
        if match is not None:
            raise ValueError("Image belongs to multiple book profiles")
        # A JP2 opened on its own can be page 1 in every project.
        match = data, images.index(source) + 1
    return match


def load_book(directory, source, page, *, source_page=None):
    """Fit only reviewed examples for this exact source, excluding the target page."""
    if not directory or not source or not re.fullmatch("[0-9a-f]{64}", source) or not page or page < 1:
        return None
    try:
        selected = _book_data(Path(directory), source, page)
        if selected is None:
            return None
        data, target = selected
        excluded = {target}
        if data["version"] == 1 and source_page is not None:
            if type(source_page) is not int or source_page < 1:
                raise ValueError("Invalid book source page")
            excluded = {source_page}
            if data.get("page_basis") != "source":
                # Legacy project and native-resolution profiles used
                # different numbering. Neither may vote for this page.
                excluded.add(page)
        from fastimr import BookReader

        examples = []
        for item in data["examples"]:
            if (type(item["page"]) is not int or item["page"] < 1
                    or (data["version"] == 2 and item["page"] > len(data["images"]))):
                raise ValueError("Invalid reference page")
            if item["page"] in excluded:
                continue
            width, height = item["size"]
            if (type(width) is not int or type(height) is not int
                    or not (10 <= height <= 180 and 6 <= width <= 10*height)):
                raise ValueError("Invalid reference size")
            pixels = base64.b64decode(item["gray"], validate=True)
            if len(pixels) != width*height or not isinstance(item["latex"], str):
                raise ValueError("Invalid reference data")
            examples.append((Image.frombytes("L", (width, height), pixels), item["latex"]))
        if not examples:
            return None
        # Refit the two optional layers on exactly the eligible crops.
        # A profile's full-book statistics never enter this page's fit.
        layers = os.environ.get("YAGF_FASTIMR_BOOK_LAYERS", "").strip().lower()
        if layers and "layers" in signature(BookReader).parameters:
            return BookReader(examples, layers=layers)
        return BookReader(examples)
    except (ImportError, OSError, TypeError, KeyError, ValueError, RuntimeError) as error:
        print(f"Skipping optional FastIMR book profile: {error}", file=sys.stderr)
        return None


def _edge_rows(band, cutoff, paper):
    """Continue only strokes connected to the crop until their ink stops."""
    active = band[0] < cutoff
    extra = []
    for row in band[1:]:
        near = active.copy()
        near[1:] |= active[:-1]
        near[:-1] |= active[1:]
        dark = row < cutoff
        if not (near & dark).any():
            return extra
        active = np.zeros_like(near)
        ends = np.flatnonzero(np.diff(dark, prepend=False, append=False))
        for left, right in ends.reshape(-1, 2):
            if near[left:right].any():
                active[left:right] = True
        extra.append(np.where(active, row, paper))
    # No clear end to the mark before the limit or page boundary.
    return []


def _overline_rows(image, box, cutoff):
    """Include a nearby rule only if it ends at both sides of this span."""
    x, y, right, bottom = box
    width, height = right-x, bottom-y
    pad = max(3, round(.14*height))
    top = y-round(.3*height)
    if width < 1.15*height or top < 0 or x < pad or right+pad > image.width:
        return []
    band = np.asarray(image.crop((x-pad, top, right+pad, y)).convert("L"))
    dark = band < cutoff
    occupied = np.flatnonzero(dark[:, pad:-pad].any(axis=1))
    if not len(occupied):
        return []
    end = int(occupied[-1])+1
    start = end
    while start and dark[start-1, pad:-pad].all():
        start -= 1
    if (not start or not 1 <= end-start <= max(2, .11*height)
            or dark[start:end, [0, -1]].any() or dark[start-1].any()
            or len(band)-end > .17*height):
        return []
    return list(band[start:, pad:-pad][::-1])


def _print_crop(image, box, crop):
    """Recover a clipped descender or accent from the original page."""
    x, y, right, bottom = box
    if not (10 <= crop.height <= 165 and 6 <= crop.width <= 1800):
        return crop
    gray = np.asarray(crop)
    if min(gray[0].min(), gray[-1].min()) >= 185 and crop.width < 1.15*crop.height:
        return crop
    paper = int(np.searchsorted(np.bincount(gray.ravel(), minlength=256).cumsum(), .72*gray.size))
    contrast = paper-int(gray.min())
    if contrast < 45:
        return crop
    cutoff = paper-.38*contrast
    margin = max(4, round(.35*crop.height)+1)
    top = max(0, y-margin)
    end = min(image.height, bottom+margin)
    up, down = [], []
    if y > top and gray[0].min() < cutoff:
        band = np.vstack((np.asarray(image.crop((x, top, right, y)).convert("L")), gray[0]))
        up = _edge_rows(band[::-1], cutoff, paper)
    elif gray[0].min() >= cutoff:
        up = _overline_rows(image, box, cutoff)
    if bottom < end and gray[-1].min() < cutoff:
        band = np.vstack((gray[-1], np.asarray(image.crop((x, bottom, right, end)).convert("L"))))
        down = _edge_rows(band, cutoff, paper)
    if not up and not down:
        return crop
    return Image.fromarray(np.vstack([*reversed(up), gray, *down]).astype(np.uint8))


def _read_print(reader, crop, extended, *args, detail=None):
    """Keep the original if extending a clipped stroke does not help."""
    answer = reader(crop, *args)
    if extended is not crop:
        other = reader(extended, *args)
        if (other and other[1] >= .93 and answer
                and other[0] == r"\overline{" + answer[0] + "}"):
            return other
        if other and other[1] >= .92 and (not answer or other[1] > answer[1]+.01):
            return other
    if not answer and detail is not None:
        high = reader(detail, *args)
        if high and _strong_layout(*high):
            return high
    return answer


def _strong_layout(text, confidence, minimum=.96):
    """Reserve the expensive retry for ambiguous letters and simpler layouts."""
    if r"\sqrt" in text or r"\frac{" in text:
        return confidence >= .90
    # A complete one-letter assignment has both operands and a printed
    # relation. Re-reading it as a display can introduce spurious styles.
    if confidence >= .98 and re.fullmatch(r"[A-Za-z]=(?:[A-Za-z]|\d+)[.,;]?", text):
        return True
    if confidence >= .99 and (PAIR.fullmatch(text) and "\\" in text or
                              re.fullmatch(r"[A-Za-z]\(\\[A-Z][a-z]+\)[.,;]?", text)):
        return True
    return confidence >= minimum and (
        any(text.count(c) >= 2 for c in "_=,")
        or ("\\" in text and text.count("(") >= 2)
        or bool(re.search(r"\\(?:(?:arc)?(?:sin|cos|tan)|ln|log|exp|operatorname\{(?:arc)?c?tg\})(?![a-zA-Z])", text)
                and ("=" in text or "'" in text or "(" in text))
        or bool(re.fullmatch(r"\\?\|[^|]+\\?\|(?:\^\{\d+\})?[.,;]?", text))
        or bool(re.fullmatch(r"\(\d+(?:\^\{\d+\}\d*)*\)[.,;]?", text))
    )


def _book_choice(initial, high, detail, verifier):
    """Keep the original match unless finer ink supports the change."""
    if not high:
        return initial, False
    text, score = high
    if initial and text == initial[0]:
        return (high, True) if score > initial[1] else (initial, False)
    if not initial and _strong_layout(*high, minimum=.92):
        return high, True
    if not initial and verifier and score >= .90:
        # A book can distinguish rho from p or nu from v. Confirm
        # the comparison, its direction and its complete right side
        # independently before changing the letter.
        relation = re.fullmatch(r"\\(rho|nu|mu|lambda|alpha|beta)([<>]\d+[.,;]?)", text)
        if relation:
            check = verifier.printed(detail, "", gated=True)
            if check and check[1] >= .87 and check[0].endswith(relation[2]):
                base = check[0][:-len(relation[2])]
                similar = {"rho": "p", "nu": "v", "mu": "u", "lambda": "l", "alpha": "a", "beta": "b"}
                if check[0] == text or base == similar[relation[1]]:
                    return high, True
    # A book match alone can confuse an index with punctuation. For a
    # single script require the general print model to agree with the
    # book as well. Never drop a mathematical operator to improve a score.
    if not verifier or not any(c in text for c in "_^"):
        return initial, False
    if initial:
        old, prior = initial
        if any(text.count(c) < old.count(c) for c in "_^=+-<>/()[]'"):
            return initial, False
        # A faint equality can vanish between two indexed products.
        # Keep every original glyph and verify the restored relation
        # without the book before preferring the finer rendering.
        if (score >= .96 and text.count("=") == 1 and text.replace("=", "") == old
                and all("_{" in side for side in text.split("="))):
            check = verifier.printed(detail, "", gated=True)
            if check and check[0] == text and check[1] >= .94:
                return high, True
        if score >= .92 and score >= prior+.05 and _strong_layout(*high, minimum=.92):
            return high, True
    if score >= .96:
        check = verifier.printed(detail, "", gated=True)
        if check and check[0] == text and check[1] >= .94:
            return high, True
    return initial, False


def _repeated_scripts(results, candidates):
    """Confirm a weak source match with two independent book matches.

    Compare only the script and its base. Keep punctuation from this
    crop. Never vote across pages, count a second view of the same ink,
    or let one recovered reading supply evidence for the next one.
    """
    def separate(a, b):
        x, y, w, h = a
        u, v, p, q = b
        return x+w <= u or u+p <= x or y+h <= v or v+q <= y

    known = {}
    for entry in results:
        if entry.get("verification") == "book-glyphs" and entry["confidence"] >= .98:
            known.setdefault(entry["text"].rstrip(".,;"), []).append(entry["box"])
    for i, (text, score) in candidates.items():
        if results[i].get("text"):
            continue
        boxes = [results[i]["box"]]
        for box in known.get(text.rstrip(".,;"), ()):
            if all(separate(box, b) for b in boxes):
                boxes.append(box)
            if len(boxes) == 3:
                results[i].pop("error", None)
                results[i].update(text=text, confidence=score, mode="inline-book",
                                  verification="book-glyphs", source_scale=2)
                yield i
                break


def _use_print(entry, match):
    entry.pop("error", None)
    entry.update(text=match[0], confidence=match[1], mode="expression", verification="print")


def _gated_print(verifier, reading, crop, original, extended, parameters):
    """Keep a whole printed span when the script model confirms math.

    A short script prediction may cover only the first few symbols. Let the
    print reader see all the ink before retrying with the display decoder.
    Preserve reliable pairs and calls as competing readings.
    """
    if "gated" not in parameters or reading.math_score < .90:
        return None
    trusted = trusted_script(reading, crop) or compact_notation(reading, crop)
    check = partial(verifier.printed, gated=True)
    if trusted and "original_confidence" in parameters:
        check = partial(check, original_confidence=reading.confidence)
    match = _read_print(check, original, extended, reading.latex if trusted else "")
    if not match:
        # The sequence reader may identify the crop as math but be
        # unsure about a single letter. Require visual confirmation.
        if not trusted and hasattr(type(verifier), "confirm_symbol"):
            return verifier.confirm_symbol(original, reading.latex, reading.confidence)
        return None
    text, score = match
    if (score >= .92 or _strong_layout(text, score, minimum=.84)
            or score >= .84 and ("=" in text or reading.latex == text)):
        return match
    return None


def _weak_pair(entry):
    if entry.get("mode") in ("expression", "inline") and entry.get("confidence", 1) < .90:
        text = entry.get("text", "").replace(" ", "")
        if PAIR.fullmatch(text):
            return text


def _retry_small_fraction(reader, crop, deadline):
    """Recheck a failed crop with a visible stack of two small figures."""
    w, h = crop.size
    if not (24 <= h <= 120 and h <= w <= 8*h):
        return None
    gray = np.asarray(crop.convert("L"))
    paper = int(np.searchsorted(np.bincount(gray.ravel(), minlength=256).cumsum(), .72*gray.size))
    contrast = paper-int(gray.min())
    if contrast < 45:
        return None
    ink = gray < paper-.30*contrast

    def edges(mask):
        return np.flatnonzero(np.diff(mask, prepend=False, append=False))

    # Look for an isolated column containing a thin rule and a figure on
    # either side. An equals sign or a dot above a letter has only two bands.
    for left, right in edges(ink.any(0)).reshape(-1, 2):
        width = right-left
        if not .20*h <= width <= .85*h:
            continue
        column = ink[:, left:right]
        rows = edges(column.any(1))
        if len(rows) != 6:
            continue
        a, b, top, bottom, c, d = rows
        if (min(b-a, d-c) >= .22*h and bottom-top <= .10*h and .33*h <= top <= .61*h
                and column[top:bottom].sum(1).max() >= .90*width):
            break
    else:
        return None

    # The thin gaps around the rule can disappear when resampling. Require
    # two complete matching readings, including any terminal punctuation.
    y, x = np.nonzero(ink)
    tight = crop.crop((x.min(), y.min(), x.max()+1, y.max()+1))
    votes = []
    for height in (32, 36):
        if time.monotonic() >= deadline:
            return None
        size = round(tight.width*height/tight.height), height
        match = reader(tight.resize(size, Image.Resampling.BICUBIC), "")
        if not match or match[1] < .90 or not re.search(r"\\frac\{\d\}\{[1-9]\}", match[0]):
            return None
        votes.append(match)
    if votes[0][0] == votes[1][0] and max(p for _, p in votes) >= .94:
        return min(votes, key=lambda v: v[1])
    return None


def _verify_print(verifier, parameters, entry, crop, extended, detail):
    if entry.get("mode") == "inline-book" or entry.get("verification") == "print":
        return
    read = verifier.printed
    if entry.get("mode") in ("expression", "inline") and "sequence" in parameters:
        read = partial(read, sequence=True)
        if "original_confidence" in parameters:
            read = partial(read, original_confidence=entry["confidence"])
    match = _read_print(read, crop, extended, entry.get("text", ""),
                        detail=detail if not entry.get("text") else None)
    if not match and detail is not None and (pair := _weak_pair(entry)):
        # A low-confidence script can improve on the original scan, even
        # when the spelling is unchanged. The high-resolution reading
        # must preserve the base, the script side and any trailing stop.
        high = read(detail, pair) or read(detail, "")
        if high and high[1] >= .98 and PAIR.fullmatch(high[0]):
            def skeleton(text):
                return re.sub(r"\{[^{}]+\}", "{}", text)
            digits = re.findall(r"\{(\d)\}", pair)
            if skeleton(high[0]) == skeleton(pair) and (not digits or high[0] == pair):
                match = high
    if match:
        _use_print(entry, match)


def _resolve_script(entry, crop, uncertain, compact, spatial, deadline):
    if uncertain:
        match = spatial.check(uncertain, crop, deadline, entry.get("text", ""))
        if match:
            entry.pop("error", None)
            entry.update(text=match.latex, confidence=match.confidence, mode="spatial")
    # Keep a more precise alphabet if it agrees with the short span.
    if compact and not same_styled_notation(entry.get("text", ""), compact.latex):
        entry.pop("error", None)
        entry.update(text=compact.latex, confidence=compact.confidence, mode="inline")


def _crop(image, box, exclusions):
    crop = image.crop(box).convert("L")
    for rect in exclusions:
        crop.paste(255, rect)
    return crop


def recognize(readers, image, boxes, deadline, retry_path=None, *,
              book_pairs=None, verifier=None, spatial=None, detail=None, book=None, masks=None,
              symbol_crops=(), symbol_check=None):
    results = []
    masks = masks or {}
    use_print = "inline" in readers and verifier and hasattr(type(verifier), "printed")
    # Older FastIMR wheels expose only a subset of the verification options.
    parameters = signature(verifier.printed).parameters if use_print else {}
    display_options = {}
    retry_rows = False
    if "display" in readers:
        display_parameters = signature(readers["display"].recognize_many).parameters
        if book is not None and "book" in display_parameters:
            display_options["book"] = book
        if "equation_rows" in display_parameters:
            # A band proposed by the page analyser is already isolated.
            # For a mixed selection let the expression and line readers
            # try horizontal equations before asking the layout reader.
            if readers.keys() == {"display"}:
                display_options["equation_rows"] = True
            else:
                retry_rows = True
    # Finish the inexpensive inline passes on the entire page before a
    # difficult crop can exhaust the page budget in the display decoder.
    # Keep only proposals and box indices across batches, never page pixels.
    deferred = {}
    candidates = {}
    for start in range(0, len(boxes), 32):
        batch = boxes[start:start + 32]
        entries = [{"box": [x, y, right-x, bottom-y]} for x, y, right, bottom in batch]
        crops = {}
        originals = {}
        extended = {}
        for i, box in enumerate(batch):
            if time.monotonic() >= deadline:
                break
            crop = _crop(image, box, masks.get(start+i, ()))
            if start+i in symbol_crops:
                # This rectangle holds exactly one suspect printed mark.
                # Never turn it into a formula through another decoder.
                entry = entries[i]
                match = symbol_check(crop) if symbol_check else None
                if match and match[1] >= .97:
                    entry.update(text=match[0], confidence=match[1], mode="symbol")
                else:
                    entry.update(mode="unchanged")
                continue
            bounds = ImageOps.invert(crop).point(lambda v: 255 if v > 65 else 0).getbbox()
            if bounds:
                if use_print or (book is not None and "inline" in readers):
                    extended[i] = _print_crop(image, box, crop)
                crops[i] = crop.crop(bounds)
                originals[i] = crop
        pending = list(crops)
        details = source_crops(detail, start, originals, deadline)
        if readers.keys() == {"display"}:
            # The band was found on the finer raster. Keep the limits,
            # fraction rules and scripts from that view together, while
            # reporting the result in the original page coordinates.
            for i, high in details.items():
                bounds = ImageOps.invert(high).point(lambda v: 255 if v > 65 else 0).getbbox()
                if bounds:
                    crops[i] = high.crop(bounds)
                    entries[i]["source_scale"] = 2
        if book is not None and "inline" in readers:
            # A matching pair of reviewed book glyphs provides the math
            # gate for the independent print comparison.
            check = verifier if use_print and "gated" in parameters else None
            for i, crop in originals.items():
                if time.monotonic() >= deadline:
                    break
                initial = _read_print(book.recognize, crop, extended[i])
                high = book.recognize(details[i]) if i in details else None
                match, source = _book_choice(initial, high, details.get(i), check)
                if match:
                    entries[i].update(text=match[0], confidence=match[1], mode="inline-book",
                                      verification="book-glyphs")
                    if source:
                        entries[i]["source_scale"] = 2
                elif high and high[1] >= .90 and PAIR.fullmatch(high[0].rstrip(".,;")):
                    candidates[start+i] = high
            pending = [i for i in pending if "text" not in entries[i]]
        alternatives = {}
        compact = {}
        uncertain = {}
        for mode, reader in readers.items():
            if not pending or time.monotonic() >= deadline:
                break
            # The expression reader adjusts contrast before locating ink.
            # Trimming first can lose the faint edge of a small Greek letter.
            inputs = originals if mode == "expression" else crops
            options = display_options if mode == "display" else {}
            readings = reader.recognize_many((inputs[i] for i in pending), **options)
            extra = {}
            if mode == "expression" and details and time.monotonic() < deadline:
                missing = [i for i, reading in zip(pending, readings, strict=True)
                           if i in details and (not reading or reading.confidence < .80)]
                if missing:
                    extra = dict(zip(missing, reader.recognize_many(details[i] for i in missing), strict=True))
            retry = []
            for i, reading in zip(pending, readings, strict=True):
                if mode == "expression" and "inline" in readers and time.monotonic() < deadline:
                    # Older FastIMR distributions only expose check().
                    if verifier and hasattr(type(verifier), "recover"):
                        text = reading.latex if reading else ""
                        recovered = verifier.recover(originals[i], text)
                        if i in details:
                            high = verifier.recover(details[i], text)
                            if high and (not recovered or high[0] == recovered[0]):
                                recovered = high
                            elif high:
                                recovered = None
                        if recovered and recovered[0] != text:
                            entries[i].update(text=recovered[0], confidence=recovered[1],
                                              mode=mode, verification="marks")
                            continue
                    second = extra.get(i)
                    if second and second.confidence >= .92 and (not reading or second.latex == reading.latex):
                        entries[i].update(text=second.latex, confidence=second.confidence,
                                          mode=mode, verification="source")
                        continue
                # Old line logits can give very high scores to flattened,
                # out-of-vocabulary notation. Prefer a general model there.
                wide = crops[i].width > 7*crops[i].height
                if reading and "inline" in readers:
                    if mode == "inline" and book_pairs and crops[i].width <= 3*crops[i].height:
                        match = book_choice(reading, book_pairs.get(str(start+i)))
                        if match:
                            entries[i].update(text=match.latex, confidence=match.confidence, mode="inline-book")
                            continue
                    if mode == "inline" and use_print and time.monotonic() < deadline:
                        match = _gated_print(verifier, reading, crops[i], originals[i], extended[i], parameters)
                        if match:
                            _use_print(entries[i], match)
                            continue
                    if verifier and (mode != "inline" or reading.math_score >= .98):
                        checked = verifier.check(originals[i], reading.latex, reading.confidence,
                                                 [v.latex for v in reading.alternatives])
                        if checked:
                            entries[i].update(text=checked[0], confidence=checked[1], mode=mode,
                                              verification="glyph")
                            continue
                if (mode == "expression" and "line" in readers and reading is not None
                        and not EXTENDED.search(reading.latex)):
                    # Preserve the specialist readers for ordinary equations.
                    alternatives[i] = reading
                    retry.append(i)
                elif mode == "inline" and reading is not None and not trusted_script(reading, crops[i]):
                    if compact_notation(reading, crops[i]):
                        compact[i] = reading
                    elif spatial:
                        uncertain[i] = reading
                    retry.append(i)
                elif (reading is None
                        or (mode == "line" and wide and reading.confidence < .98)
                        or (retry_path and mode == "scientific" and reading.confidence < .85)):
                    retry.append(i)
                else:
                    entries[i].update(text=reading.latex, confidence=reading.confidence, mode=mode)
            pending = retry
        for i in pending:
            if i in alternatives:
                reading = alternatives[i]
                entries[i].update(text=reading.latex, confidence=reading.confidence, mode="expression")
        pending = [i for i in pending if i not in alternatives]
        if retry_rows and pending and time.monotonic() < deadline:
            readings = readers["display"].recognize_many(
                (crops[i] for i in pending), equation_rows=True, **display_options)
            for i, reading in zip(pending, readings, strict=True):
                if reading:
                    entries[i].update(text=reading.latex, confidence=reading.confidence, mode="display")
            pending = [i for i in pending if "text" not in entries[i]]
        # A complete, strongly supported layout can avoid a much slower
        # image-to-LaTeX retry. Keep the existing retry for uncertain words,
        # individual scripts and any competing compact or spatial reading.
        if retry_path and use_print:
            for i in pending:
                if time.monotonic() >= deadline:
                    break
                if i in compact or i in uncertain:
                    # A blurred fraction bar can leave only an ambiguous
                    # script prediction. Check for both operands and a
                    # complete stack on the source before the line retry.
                    if i in uncertain and i in details and originals[i].height >= 28:
                        high = verifier.printed(details[i], "")
                        if high and high[1] >= .95 and r"\frac{" in high[0]:
                            _use_print(entries[i], high)
                            del uncertain[i]
                    continue
                match = _read_print(verifier.printed, originals[i], extended[i], "", detail=details.get(i))
                if match and _strong_layout(*match):
                    _use_print(entries[i], match)
            pending = [i for i in pending if "text" not in entries[i]]
        if retry_path and "inline" in readers:
            for i in pending:
                deferred[start+i] = uncertain.get(i), compact.get(i)
        elif retry_path:
            fallback(retry_path, batch, entries, pending, deadline, masks, start)
        for i, crop in originals.items():
            if start+i in deferred:
                continue
            entry = entries[i]
            _resolve_script(entry, crop, uncertain.get(i), compact.get(i), spatial, deadline)
            if use_print and time.monotonic() < deadline:
                _verify_print(verifier, parameters, entry, crop, extended[i], details.get(i))
        results.extend(entries)
        progress = {"done": len(results)-len(deferred), "total": len(boxes)}
        print("YAGF_PROGRESS", json.dumps(progress), file=sys.stderr, flush=True)
    if candidates:
        for i in _repeated_scripts(results, candidates):
            deferred.pop(i, None)
    if deferred and use_print:
        # A page of difficult crops can exhaust the deadline in the
        # fallback decoder. Check small printed fractions first, after
        # all book matches, without displacing a compact reading.
        for i, (_, compact) in list(deferred.items()):
            if time.monotonic() >= deadline:
                break
            if compact:
                continue
            crop = _crop(image, boxes[i], masks.get(i, ()))
            match = _retry_small_fraction(verifier.printed, crop, deadline)
            if match:
                _use_print(results[i], match)
                del deferred[i]
    if deferred:
        fallback(retry_path, boxes, results, list(deferred), deadline, masks)
        for i, (uncertain, compact) in deferred.items():
            entry = results[i]
            crop = _crop(image, boxes[i], masks.get(i, ()))
            _resolve_script(entry, crop, uncertain, compact, spatial, deadline)
            if use_print and time.monotonic() < deadline:
                retry_detail = not entry.get("text") or _weak_pair(entry)
                high = source_crops(detail, i, {0: crop}, deadline).get(0) if retry_detail else None
                _verify_print(verifier, parameters, entry, crop, _print_crop(image, boxes[i], crop), high)
        print("YAGF_PROGRESS", json.dumps({"done": len(results), "total": len(boxes)}),
              file=sys.stderr, flush=True)
    for entry in results:
        if "text" not in entry and "error" not in entry and entry.get("mode") != "unchanged":
            entry["error"] = ("Formula time budget exhausted" if time.monotonic() >= deadline
                              else "FastIMR could not read this equation crop.")
    return results


def review_confidences(results, image, boxes, masks, deadline):
    """Score only the final inline choice. Selection still uses raw scores."""
    try:
        from fastimr import ConfidenceModel
    except ImportError:
        return  # Older versions return only the decoder confidence.
    try:
        model = ConfidenceModel(os.environ.get("YAGF_FASTIMR_CONFIDENCE_MODEL") or None)
        for i, (entry, box) in enumerate(zip(results, boxes, strict=True)):
            if time.monotonic() >= deadline:
                break
            if (entry.get("mode") not in ("inline", "inline-book", "expression")
                    or not entry.get("text") or "confidence" not in entry):
                continue
            crop = _crop(image, box, masks.get(i, ()))
            entry["review_confidence"] = model.estimate(
                crop, entry["text"], entry["confidence"], verification=entry.get("verification"))
    except (OSError, ValueError, RuntimeError) as error:
        print(f"Skipping optional FastIMR review estimate: {error}", file=sys.stderr)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("boxes", nargs="?", type=Path)
    parser.add_argument("--time-budget", type=float, required=True)
    mode = parser.add_mutually_exclusive_group()
    mode.add_argument("--inline", action="store_true")
    mode.add_argument("--display-only", action="store_true")
    parser.add_argument("--spelling", action="store_true")
    parser.add_argument("--symbol-crops", help="Comma-separated indices of isolated marks in a spelling batch")
    parser.add_argument("--local-fallback", action="store_true")
    parser.add_argument("--book-pairs", type=Path)
    parser.add_argument("--masks", type=Path, help="Excluded rectangles relative to each crop")
    parser.add_argument("--book-source")
    parser.add_argument("--book-page", type=int)
    parser.add_argument("--book-source-page", type=int)
    parser.add_argument("--detail", type=Path)
    args = parser.parse_args()
    deadline = time.monotonic() + args.time_budget
    try:
        from fastimr import Reader
        readers = readers_for(Reader, args.inline, args.spelling, display_only=args.display_only)
    except (ImportError, TypeError, ValueError) as error:
        sys.exit(f"Install FastIMR 0.7.0 in the selected Python environment ({error}).")
    try:
        installed = version("fastimr")
    except PackageNotFoundError:
        pass  # Source checkouts can run without installed distribution metadata.
    else:
        print("YAGF_PROGRESS", json.dumps({"model_version": installed}), file=sys.stderr, flush=True)
    with Image.open(args.image) as image:
        boxes = json.loads(args.boxes.read_text()) if args.boxes else [[0, 0, *image.size]]
        symbols = set()
        if args.symbol_crops:
            if not (args.inline and args.spelling and re.fullmatch(r"[0-9]+(?:,[0-9]+)*", args.symbol_crops)):
                sys.exit("Symbol checks require indices in an inline spelling batch.")
            symbols = {int(i) for i in args.symbol_crops.split(",")}
            if any(i >= len(boxes) for i in symbols):
                sys.exit("Invalid FastIMR symbol crop index.")
        for x, y, right, bottom in boxes:
            if not (0 <= x < right <= image.width and 0 <= y < bottom <= image.height):
                sys.exit("Invalid FastIMR equation crop.")
        masks = {}
        if args.masks:
            for key, rects in json.loads(args.masks.read_text()).items():
                i = int(key)
                if not 0 <= i < len(boxes):
                    sys.exit("Invalid FastIMR crop mask index.")
                x, y, r, b = boxes[i]
                for left, top, end, stop in rects:
                    if not (0 <= left < end <= r-x and 0 <= top < stop <= b-y):
                        sys.exit("Invalid FastIMR crop mask.")
                masks[i] = rects
        retry_path = args.image if args.local_fallback and not args.spelling and not args.display_only else None
        verifier = spatial = book_pairs = book = None
        if not args.spelling:
            book = load_book(os.environ.get("YAGF_FASTIMR_BOOK_DIR"), args.book_source, args.book_page,
                             source_page=args.book_source_page)
        symbol_check = None
        if args.inline and (not args.spelling or symbols):
            if not args.spelling and args.book_pairs:
                book_pairs = json.loads(args.book_pairs.read_text())
            try:
                from fastimr import InlineVerifier
            except ImportError:
                pass  # Older FastIMR wheels have no independent glyph classifier.
            else:
                # Spelling batches can also contain ordinary text. Enabling
                # a glyph check cannot change how the other crops are read.
                if args.spelling:
                    symbol_check = getattr(InlineVerifier(), "symbol", None)
                else:
                    verifier = InlineVerifier()
            if not args.spelling and args.local_fallback and os.environ.get("YAGF_FASTIMR_SPATIAL_RETRY", "1") != "0":
                spatial = SpatialRetry(Reader)
        results = recognize(readers, image, boxes, deadline, retry_path,
                            book_pairs=book_pairs, verifier=verifier, spatial=spatial, detail=args.detail,
                            book=book, masks=masks, symbol_crops=symbols, symbol_check=symbol_check)
        if args.inline and not args.spelling:
            review_confidences(results, image, boxes, masks, deadline)
        print(json.dumps(results, allow_nan=False))


if __name__ == "__main__":
    main()
