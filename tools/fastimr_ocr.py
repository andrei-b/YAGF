"""Read YAGF formula crops with FastIMR and a local-only Rapid LaTeX fallback."""

import argparse
import base64
from contextlib import nullcontext
from importlib.metadata import PackageNotFoundError, version
import json
import os
from pathlib import Path
import re
import sys
import time

from PIL import Image, ImageOps


def readers_for(reader, inline, spelling=False):
    """Keep the book-aware script pass independent of spelling proposals."""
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


def fallback(path, boxes, entries, pending, deadline):
    """Retry only unresolved ink. No remote service or invented confidence."""
    if not pending or time.monotonic() >= deadline:
        return
    try:
        from math_ocr import recognize as rapid
    except ImportError:
        return  # A standalone FastIMR environment may lack Rapid LaTeX.
    try:
        readings = rapid(path, [boxes[i] for i in pending],
                         time_budget=deadline-time.monotonic(), crop_timeout=8)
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


def load_book(directory, source, page):
    """Fit only reviewed examples for this exact source, excluding the target page."""
    if not directory or not source or not re.fullmatch("[0-9a-f]{64}", source) or not page or page < 1:
        return None
    path = Path(directory) / (source + ".json")
    if not path.is_file():
        return None
    try:
        from fastimr import BookReader

        if path.stat().st_size > 8 * 1024 * 1024:
            raise ValueError("Book profile is too large")
        data = json.loads(path.read_text(encoding="utf-8"))
        if data["source_sha256"] != source or data["version"] != 1:
            raise ValueError("Wrong book or profile version")
        examples = []
        for item in data["examples"]:
            if type(item["page"]) is not int or item["page"] < 1:
                raise ValueError("Invalid reference page")
            if item["page"] == page:
                continue
            width, height = item["size"]
            if not (10 <= height <= 180 and 6 <= width <= 10*height):
                raise ValueError("Invalid reference size")
            pixels = base64.b64decode(item["gray"], validate=True)
            if len(pixels) != width*height or not isinstance(item["latex"], str):
                raise ValueError("Invalid reference data")
            examples.append((Image.frombytes("L", (width, height), pixels), item["latex"]))
        return BookReader(examples) if examples else None
    except (ImportError, OSError, TypeError, KeyError, ValueError, RuntimeError) as error:
        print(f"Skipping optional FastIMR book profile: {error}", file=sys.stderr)
        return None


def recognize(readers, image, boxes, deadline, retry_path=None, *,
              book_pairs=None, verifier=None, spatial=None, detail=None, book=None):
    results = []
    for start in range(0, len(boxes), 32):
        batch = boxes[start:start + 32]
        entries = [{"box": [x, y, right-x, bottom-y]} for x, y, right, bottom in batch]
        crops = {}
        originals = {}
        for i, box in enumerate(batch):
            if time.monotonic() >= deadline:
                break
            crop = image.crop(box).convert("L")
            bounds = ImageOps.invert(crop).point(lambda v: 255 if v > 65 else 0).getbbox()
            if bounds:
                if book is not None and "inline" in readers:
                    match = book.recognize(crop)
                    if match:
                        entries[i].update(text=match[0], confidence=match[1], mode="inline-book",
                                          verification="book-glyphs")
                        continue
                crops[i] = crop.crop(bounds)
                originals[i] = crop
        pending = list(crops)
        details = source_crops(detail, start, originals, deadline) if "inline" in readers else {}
        alternatives = {}
        compact = {}
        uncertain = {}
        for mode, reader in readers.items():
            if not pending or time.monotonic() >= deadline:
                break
            # The expression reader adjusts contrast before locating ink.
            # Trimming first can lose the faint edge of a small Greek letter.
            inputs = originals if mode == "expression" else crops
            readings = reader.recognize_many(inputs[i] for i in pending)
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
        if retry_path:
            fallback(retry_path, batch, entries, pending, deadline)
        for i, reading in uncertain.items():
            entry = entries[i]
            match = spatial.check(reading, originals[i], deadline, entry.get("text", ""))
            if match:
                entry.pop("error", None)
                entry.update(text=match.latex, confidence=match.confidence, mode="spatial")
        # These crops were already eligible for local retry. Keep a more
        # precise alphabet if it agrees, otherwise use the complete short span.
        for i, reading in compact.items():
            entry = entries[i]
            if not same_styled_notation(entry.get("text", ""), reading.latex):
                entry.pop("error", None)
                entry.update(text=reading.latex, confidence=reading.confidence, mode="inline")
        for entry in entries:
            if "text" not in entry and "error" not in entry:
                entry["error"] = ("Formula time budget exhausted" if time.monotonic() >= deadline
                                  else "FastIMR could not read this equation crop.")
        results.extend(entries)
        progress = {"done": len(results), "total": len(boxes)}
        print("YAGF_PROGRESS", json.dumps(progress), file=sys.stderr, flush=True)
    return results


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("image", type=Path)
    parser.add_argument("boxes", nargs="?", type=Path)
    parser.add_argument("--time-budget", type=float, required=True)
    parser.add_argument("--inline", action="store_true")
    parser.add_argument("--spelling", action="store_true")
    parser.add_argument("--local-fallback", action="store_true")
    parser.add_argument("--book-pairs", type=Path)
    parser.add_argument("--book-source")
    parser.add_argument("--book-page", type=int)
    parser.add_argument("--detail", type=Path)
    args = parser.parse_args()
    deadline = time.monotonic() + args.time_budget
    try:
        from fastimr import Reader
        readers = readers_for(Reader, args.inline, args.spelling)
    except (ImportError, TypeError, ValueError) as error:
        sys.exit(f"Install FastIMR 0.6.0 in the selected Python environment ({error}).")
    try:
        installed = version("fastimr")
    except PackageNotFoundError:
        pass  # Source checkouts can run without installed distribution metadata.
    else:
        print("YAGF_PROGRESS", json.dumps({"model_version": installed}), file=sys.stderr, flush=True)
    with Image.open(args.image) as image:
        boxes = json.loads(args.boxes.read_text()) if args.boxes else [[0, 0, *image.size]]
        for x, y, right, bottom in boxes:
            if not (0 <= x < right <= image.width and 0 <= y < bottom <= image.height):
                sys.exit("Invalid FastIMR equation crop.")
        retry_path = args.image if args.local_fallback and not args.spelling else None
        verifier = spatial = book_pairs = book = None
        if args.inline and not args.spelling:
            book = load_book(os.environ.get("YAGF_FASTIMR_BOOK_DIR"), args.book_source, args.book_page)
            if args.book_pairs:
                book_pairs = json.loads(args.book_pairs.read_text())
            try:
                from fastimr import InlineVerifier
            except ImportError:
                pass  # Older FastIMR wheels have no independent glyph classifier.
            else:
                verifier = InlineVerifier()
            if args.local_fallback and os.environ.get("YAGF_FASTIMR_SPATIAL_RETRY", "1") != "0":
                spatial = SpatialRetry(Reader)
        results = recognize(readers, image, boxes, deadline, retry_path,
                            book_pairs=book_pairs, verifier=verifier, spatial=spatial, detail=args.detail,
                            book=book)
        print(json.dumps(results, allow_nan=False))


if __name__ == "__main__":
    main()
