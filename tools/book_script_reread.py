"""Learn isolated script glyphs from a book and reread uncertain formulas."""
from collections import defaultdict
from dataclasses import dataclass
from functools import cached_property
import hashlib
from itertools import chain, islice, zip_longest
import json
from pathlib import Path
import re
import sys
from tempfile import NamedTemporaryFile
import xml.etree.ElementTree as ET

import cv2
import numpy as np
from PIL import Image

from benchmark_formula_symbols import render_mathml, tag
from reread_formula_subscripts import descriptor, shape_similarity


ROLES = ("sub", "sup")
SCRIPT_TAGS = {"msub": ("sub",), "msup": ("sup",), "msubsup": ROLES}
FLAT_TAGS = {"mi", "mn", "mo", "mrow", "mstyle", "mspace", *SCRIPT_TAGS}
SCALE = 2
EXEMPLARS_PER_ROLE = 24
LATEX_TOKEN = re.compile(r"\\[A-Za-z]+|\\[^\n]|[^\s]")


@dataclass
class Region:
    role: str
    box: tuple
    anchor: tuple
    ink: np.ndarray


@dataclass
class Example:
    page: str
    role: str
    label: str
    box: tuple
    ink: np.ndarray
    origin: str

    @cached_property
    def shape(self):
        return descriptor(self.ink)


def binary(image):
    gray = np.asarray(image.convert("L"))
    return cv2.threshold(gray, 0, 255, cv2.THRESH_BINARY_INV | cv2.THRESH_OTSU)[1]


def components(ink):
    _, labels, stats, _ = cv2.connectedComponentsWithStats(ink)
    boxes = {tuple(map(int, (x, y, x+w, y+h))): [label]
             for label, (x, y, w, h, area) in enumerate(stats[1:], 1) if area >= 4}
    # Join a dot to a vertically aligned stem before looking for scripts.
    joined = boxes.copy()
    for box in boxes:
        x, y, r, b = box
        width, height = r-x, b-y
        if box not in joined or height > width * 1.4:
            continue
        options = [stem for stem in boxes if stem in joined
                   for l, t, u, v in [stem]
                   if width <= 1.6 * (u-l) and v-t >= 2 * height and 0 <= t-b <= .55 * (v-t)
                   and l <= (x+r)/2 <= u and l < r and x < u]
        if len(options) == 1:
            stem = options[0]
            l, _, u, v = stem
            joined[min(l, x), y, max(u, r), v] = joined.pop(box) + joined.pop(stem)
    return labels, joined


def shared(a, b):
    return max(0, min(a[2], b[2]) - max(a[0], b[0])) * max(0, min(a[3], b[3]) - max(a[1], b[1]))


def script_regions(image):
    """Locate isolated, visibly raised or lowered ink to the right of a base."""
    ink = binary(image)
    labels, groups = components(ink)
    boxes = sorted(groups)
    regions = []
    for index, box in enumerate(boxes):
        x, y, right, bottom = box
        h, w = bottom-y, right-x
        if min(h, w) < 2 or h < .55*w:
            continue
        local = labels[y:bottom, x:right]
        mask = np.isin(local, groups[box])
        if np.any((local != 0) & ~mask):
            continue
        options = []
        for anchor in reversed(boxes[:index]):
            left, top, edge, end = anchor
            ah = end-top
            gap = x-edge
            if x-left > 3 * max(h, ah):
                continue
            if (ah < 5 or ah < .55 * (edge-left) or x-left < .50 * (edge-left)
                    or not (-.35 * w <= gap <= .36 * ah) or not (.24 * ah <= h <= 1.20 * ah)):
                continue
            offset = (y+bottom-top-end) / (2*ah)
            if (.20 <= offset <= .86 and y >= top+.16*ah
                    or .12 <= offset < .20 and y >= top+.28*ah and h <= .60*ah):
                role = "sub"
            elif -.86 <= offset <= -.20 and y <= top-.10*ah and bottom <= end-.16*ah:
                role = "sup"
            else:
                continue
            options.append(((abs(gap)+.20*h)/ah, anchor, role))
        if options:
            cost, anchor, role = min(options)
            if any(other_role != role and score <= cost+.15 for score, _, other_role in options):
                continue
            regions.append(Region(role, box, anchor, mask.astype(np.uint8)*255))
    # A base must itself lie on the baseline. Defer geometrically chained scripts.
    scripts = {region.box for region in regions}
    return [region for region in regions if region.anchor not in scripts]


def math_root(markup):
    return ET.fromstring(markup).find(".//{*}semantics")[0] if markup else None


def glyph_label(node):
    value = node.text or ""
    return (value if tag(node) in {"mi", "mn", "mo"} and not len(node) and len(value) == 1
            and (value.isalnum() or value == "∞") else None)


def slots(root):
    """Return single-symbol script positions in a flat, supported MathML row."""
    if root is None or any(tag(node) not in FLAT_TAGS for node in root.iter()):
        return None
    result = {}

    def visit(node, path):
        roles = SCRIPT_TAGS.get(tag(node))
        if roles:
            base = glyph_label(node[0])
            if not base or not base.isalnum() or any(not glyph_label(child) for child in list(node)[1:]):
                return False
            for index, role in enumerate(roles, 1):
                result[path + (index,)] = (role, glyph_label(node[index]))
            return True
        return all(visit(child, path + (index,)) for index, child in enumerate(node))

    return result if visit(root, ()) else None


def signature(node, skip=(), path=()):
    if path in skip:
        # Keep font attributes even when an uncertain letter becomes a digit.
        return ("glyph", tuple(sorted(node.attrib.items())))
    return (tag(node), tuple(sorted(node.attrib.items())), node.text or "",
            tuple(signature(child, skip, path + (index,)) for index, child in enumerate(node)))


def align(root, regions):
    positions = slots(root)
    if not positions:
        return {}
    aligned = {}
    for role in ROLES:
        wanted = [path for path, (position, _) in positions.items() if position == role]
        found = sorted((region for region in regions if region.role == role),
                       key=lambda region: (region.anchor[0], region.box[0]))
        if role == "sub" and found and terminal_punctuation(root, found[-1], regions):
            found.pop()
        if len(wanted) != len(found) or len({region.anchor for region in found}) != len(found):
            return {}
        aligned.update((path, (region, positions[path][1])) for path, region in zip(wanted, found))
    anchors = {}
    for path in positions:
        anchor = aligned[path][0].anchor
        if path[:-1] in anchors and anchors[path[:-1]] != anchor:
            return {}
        anchors[path[:-1]] = anchor
    order = [anchor[0] for anchor in anchors.values()]
    if any(left >= right for left, right in zip(order, order[1:])):
        return {}
    return aligned


def terminal_punctuation(root, region, regions):
    last = next((node for node in reversed(list(root.iter())) if not len(node) and tag(node) != "mspace"), None)
    if last is None or tag(last) not in {"mi", "mn", "mo"} or (last.text or "")[-1:] not in {",", ".", ";"}:
        return False
    x, y, right, bottom = region.box
    l, t, r, b = region.anchor
    return (all(other == region.box or other[2] <= x for other in (item.box for item in regions))
            and bottom-y <= .55*(b-t) and right-x <= .55*(r-l)
            and y >= t+.48*(b-t))


class GlyphBank:
    def __init__(self, examples):
        groups = defaultdict(lambda: defaultdict(list))
        used = defaultdict(list)
        self.accepted = []
        for example in examples:
            page = used[example.page]
            if any(shared(example.box, previous) for previous in page):
                continue
            page.append(example.box)
            self.accepted.append(example)
            groups[example.label, example.role][example.page].append(example)
        self.examples = defaultdict(dict)
        for (label, role), pages in groups.items():
            # Draw from different pages before taking more of one page's type.
            self.examples[label][role] = [example for row in zip_longest(*pages.values())
                                          for example in row if example is not None]

    def match(self, region, page, roles):
        query = descriptor(region.ink)
        if query is None:
            return None
        padded = np.pad(query, 2)
        scores = {}
        for label, by_role in self.examples.items():
            values = []
            examples = chain.from_iterable(
                islice((example for example in by_role.get(role, ()) if example.page != page), EXEMPLARS_PER_ROLE)
                for role in roles)
            for example in examples:
                # Simulate the sampling of the uncertain glyph while keeping the exemplar's aspect ratio.
                h, w = example.ink.shape
                size = min(region.ink.shape[0]/h, region.ink.shape[1]/w, 1.0)
                small = cv2.resize(example.ink, (max(2, round(w*size)), max(2, round(h*size))),
                                   interpolation=cv2.INTER_AREA)
                normal = example.shape
                degraded = descriptor(small)
                if normal is None:
                    continue
                score = shape_similarity(padded, normal)
                if degraded is not None:
                    score = (score + shape_similarity(padded, degraded)) / 2
                values.append((score, example))
            if values:
                scores[label] = sorted(values, key=lambda value: -value[0])
        order = sorted(scores, key=lambda label: -scores[label][0][0])
        if len(order) < 2:
            return None
        label, rival = order[:2]
        support = scores[label]
        score = support[0][0]
        margin = score - scores[rival][0][0]
        if len(support) < 2 or score < .90 or support[1][0] < .88 or margin < .04:
            return None
        return label, score, margin, support[0][1]


def restore_glyph(image, result, region, example):
    """Paint a proposed glyph within its original bounds on a temporary OCR view."""
    x, y, right, bottom = region.box
    bounds = tuple(SCALE * value for value in region.box)
    width, height = (right-x)*SCALE, (bottom-y)*SCALE
    source_h, source_w = example.ink.shape
    fit = min(width/source_w, height/source_h)
    size = max(1, round(source_w*fit)), max(1, round(source_h*fit))
    glyph = Image.fromarray(example.ink).resize(size, Image.Resampling.LANCZOS)
    local = np.asarray(image.convert("L").crop(region.box))
    background = int(np.percentile(local, 90))
    foreground = int(np.percentile(local[region.ink > 0], 15))
    if background-foreground < 48:
        return False
    view = Image.new("RGB", (width, height), (background,)*3)
    view.paste((foreground,)*3, ((width-size[0])//2, (height-size[1])//2,
                                (width-size[0])//2+size[0], (height-size[1])//2+size[1]), glyph)
    result.paste(Image.blend(result.crop(bounds), view, .78), bounds[:2])
    return True


def confirmed_paths(original, alternative, expected):
    original_slots = slots(original)
    alternative_slots = slots(alternative)
    if original_slots is None or alternative_slots is None or original_slots.keys() != alternative_slots.keys():
        return set()
    changed = {path for path, reading in original_slots.items() if alternative_slots[path] != reading}
    if any(expected.get(path) != alternative_slots[path] for path in changed):
        return set()
    return changed if signature(original, changed) == signature(alternative, changed) else set()


def script_spans(latex, positions):
    """Map script atoms to their LaTeX source ranges, in role order."""
    tokens = list(LATEX_TOKEN.finditer(latex))
    spans = defaultdict(list)
    for index, mark in enumerate(tokens[:-1]):
        if mark[0] not in {"_", "^"}:
            continue
        first = tokens[index+1]
        end = first.end()
        if first[0] == "{":
            depth = 1
            for token in tokens[index+2:]:
                depth += (token[0] == "{") - (token[0] == "}")
                if depth == 0:
                    end = token.end()
                    break
            if depth:
                return {}
        spans["sub" if mark[0] == "_" else "sup"].append((first.start(), end))
    by_path = {}
    for role in ROLES:
        paths = [path for path, (kind, _) in positions.items() if kind == role]
        if len(paths) != len(spans[role]):
            return {}
        by_path.update(zip(paths, spans[role]))
    return by_path


def anchored_slots(root, positions):
    return [(role, signature(at_path(root, path[:-1] + (0,)))) for path, (role, _) in positions.items()]


def at_path(root, path):
    for index in path:
        root = root[index]
    return root


def replace_atoms(latex, original, changes, expected, katex):
    result = latex
    for start, end, value in sorted(changes, reverse=True):
        result = result[:start] + value + result[end:]
    confirmed = confirmed_paths(original, roots([result], katex)[result], expected)
    return (result, confirmed) if confirmed else (latex, set())


def localized_reading(latex, original, retry, alternative, expected, katex):
    """Keep only supported script changes when the reread also changes surrounding OCR."""
    before, after = slots(original), slots(alternative)
    if not before or not after or anchored_slots(original, before) != anchored_slots(alternative, after):
        return latex, set()
    original_spans, retry_spans = script_spans(latex, before), script_spans(retry, after)
    changes = []
    for (path, prior), (other, reading) in zip(before.items(), after.items(), strict=True):
        if prior != reading and expected.get(path) == reading and path in original_spans and other in retry_spans:
            x, right = retry_spans[other]
            changes.append((*original_spans[path], retry[x:right]))
    return replace_atoms(latex, original, changes, expected, katex) if changes else (latex, set())


def roots(readings, katex):
    unique = list(dict.fromkeys(readings))
    parsed = {}
    for offset in range(0, len(unique), 128):
        for latex, markup in render_mathml(unique[offset:offset+128], katex).items():
            parsed[latex] = math_root(markup)
    return parsed


def read_or_error(reader, image):
    from formula_tool import read_formula

    try:
        return read_formula(reader, image), None
    except (OSError, ValueError, RuntimeError) as error:
        return "", str(error) or type(error).__name__


def review_case(case, original, aligned, bank, roles, reader, katex, *, normalize=False):
    image, latex = case["image"], case["latex"]
    output = {"latex": latex, "suggestions": []}
    matches = []
    for path, (region, old) in aligned.items():
        match = bank.match(region, case["page"], roles)
        if not match or match[0] == old or case["agreed"].get(path) == old:
            continue
        label, score, margin, example = match
        item = {"role": region.role, "slot": path, "box": region.box, "before": old, "label": label,
                "similarity": round(score, 4), "margin": round(margin, 4),
                "example_role": example.role, "example_page": example.page, "example_box": example.box}
        matches.append((margin, region, example, item))
        output["suggestions"].append(item)
    if not matches and not (normalize and aligned):
        return output
    enlarged = image.resize((image.width*SCALE, image.height*SCALE), Image.Resampling.BICUBIC)
    if normalize and aligned:
        result, error = read_or_error(reader, enlarged)
        output["normalized_latex"] = result
        if error:
            output["normalization_error"] = error
    if not matches:
        return output
    spans = script_spans(latex, slots(original))
    changes = [(*spans[item["slot"]], "{" + item["label"] + "}") for _, _, _, item in matches
               if item["slot"] in spans]
    expected = {item["slot"]: (item["role"], item["label"]) for _, _, _, item in matches}
    if changes:
        alternative, supported = replace_atoms(latex, original, changes, expected, katex)
        if supported:
            output["glyph_latex"] = alternative
    # Try a joint reconstruction once, then try the strongest glyphs individually if needed.
    strongest = sorted(matches, key=lambda row: -row[0])[:4]
    attempts = [strongest] if len(strongest) > 1 else []
    attempts.extend([match] for match in strongest)
    output["attempts"] = []
    for group in attempts:
        rebuilt = enlarged.copy()
        applied = [item for _, region, example, item in group if restore_glyph(image, rebuilt, region, example)]
        if not applied:
            continue
        digest = hashlib.sha256(rebuilt.tobytes()).digest()
        if digest not in case["reread_cache"]:
            case["reread_cache"][digest] = read_or_error(reader, rebuilt)
        alternative, error = case["reread_cache"][digest]
        attempt = {"slots": [item["slot"] for item in applied], "latex": alternative}
        output["attempts"].append(attempt)
        if error:
            attempt["error"] = error
            continue
        parsed = roots([alternative], katex)[alternative]
        expected = {item["slot"]: (item["role"], item["label"]) for item in applied}
        confirmed = confirmed_paths(original, parsed, expected)
        if not confirmed:
            alternative, confirmed = localized_reading(latex, original, alternative, parsed, expected, katex)
        if confirmed:
            for item in applied:
                if item["slot"] in confirmed:
                    item["confirmed"] = True
            output["latex"] = alternative
            break
    return output


def isolated_ink(image, box):
    from formula_tool import formula_crop

    ink = binary(formula_crop(image, box))
    x, y, w, h = cv2.boundingRect(ink)
    return ink[y:y+h, x:x+w].copy()


def encoded_crop(image):
    from base64 import b64encode
    from formula_tool import png

    return b64encode(png(image.convert("L"))).decode("ascii")


def collect_book(args, reader, book):
    from formula_tool import classify_blocks, formula_crop, page_image, png, xyxy

    pages, cases, examples = {}, {}, []
    detector = None
    source_pages, image_digests = set(), set()
    for row in book["pages"]:
        source = (args.manifest.parent / row["source"]).resolve()
        page, dpi = int(row.get("page", 1)), int(row.get("dpi", 300))
        split = row.get("split", "auto")
        key = str(row.get("id", f"{source}:{page}"))
        if (min(page, dpi) < 1 or split not in {"auto", "examples", "test"}
                or key in pages or (source, page) in source_pages):
            raise ValueError(f"Invalid or repeated source page {key}")
        source_pages.add((source, page))
        image = page_image(source, page, dpi)
        digest = hashlib.sha256(image.tobytes()).hexdigest()
        if digest in image_digests:
            raise ValueError(f"Duplicate rendered page {key}")
        image_digests.add(digest)
        pages[key] = {"source": str(source), "page": page, "dpi": dpi, "split": split}
        for glyph in row.get("glyphs", []):
            label, role, box = glyph["label"], glyph["role"], tuple(glyph["box"])
            if split == "test" or role not in ROLES or len(label) != 1 or not label.isalnum():
                raise ValueError(f"Invalid or test-page training glyph {glyph} on {key}")
            ink = isolated_ink(image, box)
            if descriptor(ink) is None:
                raise ValueError(f"Glyph box has too little ink on {key}")
            examples.append(Example(key, role, label, box, ink, "reviewed crop"))
        formulas = row.get("formulas")
        if formulas is None:
            if not args.layout_model:
                raise ValueError(f"Provide formula boxes or --layout-model for {key}")
            if detector is None:
                from service.layout_server import OnnxLayout
                detector = OnnxLayout(args.layout_model, args.threads)
            blocks = classify_blocks(detector.detect(png(image), *image.size, args.threshold))
            formulas = [{"id": f"{key}:{block['id']}", "box": xyxy(block["box"])}
                        for block in blocks if block["content"] == "math"]
        for formula in formulas:
            name, box = formula["id"], tuple(formula["box"])
            verified = formula.get("verified", "")
            if name in cases or (split == "test" and verified):
                raise ValueError(f"Duplicate formula ID or test-page training label: {name}")
            crop = formula_crop(image, box)
            digest = hashlib.sha256(crop.tobytes()).hexdigest()
            saved = saved_formula(args.first_pass, name, key, box, digest)
            if saved:
                latex, error = saved["first_latex"], saved.get("first_error")
            else:
                latex, error = read_or_error(reader, crop)
            other = saved_formula(args.agreement, name, key, box, digest)
            second = other["first_latex"] if other else ""
            cases[name] = {"page": key, "box": box, "crop_sha256": digest, "image": crop,
                           "latex": latex, "first_error": error, "second": second, "verified": verified,
                           "regions": script_regions(crop)}
        print(f"{reader.model} first pass, page {len(pages)}/{len(book['pages'])} ({len(formulas)} formulas)",
              file=sys.stderr)
    return pages, cases, examples


def saved_formula(report, name, page, box, digest):
    if report is None:
        return None
    saved = report["formulas"][name]
    if (saved["crop_sha256"] != digest or tuple(saved["box"]) != box or saved["page"] != page
            or len(saved["first_latex"]) > 65536):
        raise ValueError(f"Saved reading describes a different crop or invalid LaTeX for {name}")
    return saved


def page_box(box, formula):
    return tuple(value + formula[index % 2] for index, value in enumerate(box))


def run_book(args, reader):
    book = json.loads(args.manifest.read_text())
    if not book["book"] or not book["pages"]:
        raise ValueError("A book manifest needs a name and at least one page")
    args.first_pass = json.loads(args.first_pass.read_text()) if args.first_pass else None
    args.agreement = json.loads(args.agreement.read_text()) if args.agreement else None
    if args.first_pass and (args.first_pass["model"] != reader.model or args.first_pass["book"] != book["book"]):
        raise ValueError("Supply first-pass readings from this book and reader")
    if args.agreement and (args.agreement["model"] == reader.model or args.agreement["book"] != book["book"]):
        raise ValueError("Agreement needs a different reader on the same book")
    pages, cases, examples = collect_book(args, reader, book)
    parsed = roots(chain.from_iterable((case["latex"], case["second"], case["verified"])
                                       for case in cases.values()), args.katex)
    for case in cases.values():
        page = case["page"]
        split = pages[page]["split"]
        first, second, verified = (parsed[case[key]] for key in ("latex", "second", "verified"))
        case["aligned"] = align(first, case["regions"])
        case["agreed"] = {}
        if args.first_pass_only:
            continue
        if first is not None and second is not None and signature(first) == signature(second):
            for path, (_, label) in case["aligned"].items():
                case["agreed"][path] = label
        if split == "test":
            continue
        reviewed = align(verified, case["regions"])
        candidates = (reviewed or {path: case["aligned"][path] for path in case["agreed"]})
        for region, label in candidates.values():
            if label.isalnum() and min(region.ink.shape) >= 4:
                examples.append(Example(page, region.role, label, page_box(region.box, case["box"]), region.ink,
                                        "reviewed formula" if reviewed else "reader agreement"))
    bank = GlyphBank(examples)
    if not args.first_pass_only:
        print(f"Book glyph bank contains {len(bank.accepted)} labeled crops", file=sys.stderr)
    output = {"book": book["book"], "model": reader.model, "pages": pages, "formulas": {},
              "examples": [{"page": ex.page, "role": ex.role, "label": ex.label, "box": ex.box,
                            "origin": ex.origin, "mask_png_base64": encoded_crop(Image.fromarray(ex.ink))}
                           for ex in bank.accepted]}
    for name, case in cases.items():
        aligned = case["aligned"]
        labels = {region.box: label for region, label in aligned.values()}
        evidence = [{"role": region.role, "box": page_box(region.box, case["box"]),
                     "anchor": page_box(region.anchor, case["box"]), "first_label": labels.get(region.box),
                     "crop_png_base64": encoded_crop(case["image"].crop(region.box))}
                    for region in case["regions"]]
        row = {key: case[key] for key in ("page", "box", "crop_sha256", "first_error")}
        row.update(first_latex=case["latex"], latex=case["latex"], glyphs=evidence)
        if not args.first_pass_only and pages[case["page"]]["split"] != "examples":
            root = parsed[case["latex"]]
            case["reread_cache"] = {}
            result = review_case(case, root, aligned, bank, ROLES, reader,
                                 args.katex, normalize=args.compare_glyph_sources)
            row.update(result)
            if args.compare_glyph_sources:
                row["by_source"] = {role: review_case(case, root, aligned, bank, (role,), reader, args.katex)
                                    for role in ROLES}
        output["formulas"][name] = row
    args.output.parent.mkdir(parents=True, exist_ok=True)
    with NamedTemporaryFile(mode="w", encoding="utf-8", dir=args.output.parent, delete=False) as stream:
        temporary = Path(stream.name)
        try:
            json.dump(output, stream, indent=2, ensure_ascii=False)
            stream.write("\n")
            stream.close()
            temporary.replace(args.output)
        finally:
            temporary.unlink(missing_ok=True)
