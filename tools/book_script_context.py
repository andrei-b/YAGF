"""Rank close visual matches with nearby book notation and optional AI review."""
from collections import Counter, defaultdict
from pathlib import Path
import re
import subprocess

from PIL import ImageDraw

from book_script_reread import SCRIPT_TAGS, at_path, glyph_label, page_box, patch_labels, signature, tag
from formula_tool import page_image, png


UNICODE_SCRIPTS = {
    "sub": dict(zip("₀₁₂₃₄₅₆₇₈₉ₐₑₕᵢⱼₖₗₘₙₒₚᵣₛₜᵤᵥₓ", "0123456789aehijklmnoprstuvx", strict=True)),
    "sup": dict(zip("⁰¹²³⁴⁵⁶⁷⁸⁹ᵃᵇᶜᵈᵉᶠᵍʰⁱʲᵏˡᵐⁿᵒᵖʳˢᵗᵘᵛʷˣʸᶻ",
                    "0123456789abcdefghijklmnoprstuvwxyz", strict=True)),
}
SCRIPT_MARKER = {"sub": "_", "sup": "^"}
PROSE_ROLE = {"sub": "subscript", "sup": "superscript"}


def script_uses(root):
    uses = set()
    if root is None:
        return uses
    for node in root.iter():
        roles = SCRIPT_TAGS.get(tag(node))
        if not roles or not glyph_label(node[0]):
            continue
        for role, child in zip(roles, list(node)[1:], strict=True):
            if label := glyph_label(child):
                uses.add((signature(node[0]), role, label))
    return uses


def prose_uses(prose, base, role, label):
    atom = re.escape(label)
    marker = re.escape(SCRIPT_MARKER[role])
    escaped = re.escape(base)
    unicode_symbol = next((shape for shape, value in UNICODE_SCRIPTS[role].items() if value == label), None)
    written = rf"(?<!\w){escaped}\s*{marker}\s*(?:\{{\s*{atom}\s*\}}|{atom}(?!\w))"
    written += rf"|\b{PROSE_ROLE[role]}\s+{atom}(?!\w)"
    if unicode_symbol:
        written += rf"|(?<!\w){escaped}{unicode_symbol}(?!\w)"
    return sum(bool(re.search(written, excerpt)) for excerpt in prose)


class BookContext:
    def __init__(self, pages, cases, parsed, *, language=None, assistant=None):
        self.pages = pages
        self.language, self.assistant = language, assistant
        self.order = defaultdict(list)
        self.uses = {}
        for case in cases.values():
            self.order[case["page"]].append(case)
            first, second = script_uses(parsed[case["latex"]]), script_uses(parsed[case["second"]])
            # The strongest context is repeated notation that both original readers saw.
            self.uses[case["id"]] = (first | second, first & second)
        self.positions = {}
        for rows in self.order.values():
            rows.sort(key=lambda case: (case["box"][1], case["box"][0]))
            self.positions.update((case["id"], index) for index, case in enumerate(rows))
        self.page_cache = None

    def surrounding_prose(self, case, nearby):
        excerpts = case["context"]
        if not self.language:
            return excerpts
        page = self.pages[case["page"]]
        if self.page_cache is None or self.page_cache[0] != case["page"]:
            self.page_cache = (case["page"], page_image(Path(page["source"]), page["page"], page["dpi"]))
        image = self.page_cache[1]
        x, y, right, bottom = case["box"]
        height = max(45, min(180, 3*(bottom-y)))
        padding = min(image.width//5, 2*(right-x))
        left, end = max(0, x-padding), min(image.width, right+padding)
        boxes = [(left, max(0, y-height), end, y), (left, bottom, end, min(image.height, bottom+height))]
        for box in boxes:
            if box[3]-box[1] < 12:
                continue
            crop = image.crop(box)
            draw = ImageDraw.Draw(crop)
            for other in nearby:
                l, t, r, b = other["box"]
                if l < box[2] and r > box[0] and t < box[3] and b > box[1]:
                    draw.rectangle((l-box[0], t-box[1], r-box[0]-1, b-box[1]-1), fill="white")
            try:
                result = subprocess.run(["tesseract", "stdin", "stdout", "-l", self.language, "--psm", "6"],
                                        input=png(crop), capture_output=True, check=True, timeout=15)
                text = result.stdout.decode("utf-8", errors="replace").strip()[:600]
                if text:
                    excerpts = [*excerpts, text]
            except (OSError, subprocess.SubprocessError) as error:
                case["context_prose_error"] = str(error)
                break
        return excerpts

    def rank(self, case, original, aligned, close, katex):
        index = self.positions[case["id"]]
        current = self.order[case["page"]]
        nearby = current[max(0, index-4):index] + current[index+1:index+5]
        counts = Counter()
        for neighbor in nearby:
            seen, agreed = self.uses[neighbor["id"]]
            counts.update(seen)
            counts.update(agreed)
        prose = self.surrounding_prose(case, nearby)
        rankings = []
        for path, candidates in close.items():
            region, old = aligned[path]
            anchor = at_path(original, path[:-1] + (0,))
            base = glyph_label(anchor)
            shape = signature(anchor)
            options = []
            for candidate in candidates:
                expected = {path: (region.role, candidate.label)}
                latex, replaced = patch_labels(case["latex"], original, expected, katex)
                if replaced or candidate.label == old:
                    votes = counts[shape, region.role, candidate.label]
                    text_votes = prose_uses(prose, base, region.role, candidate.label)
                    options.append({"label": candidate.label, "latex": latex, "similarity": round(candidate.score, 4),
                                    "formula_votes": votes, "prose_votes": text_votes})
            if len(options) < 2:
                continue
            options.sort(key=lambda option: (-option["prose_votes"], -option["formula_votes"], -option["similarity"]))
            ranking = {"slot": path, "box": page_box(region.box, case["box"]), "base": base, "role": region.role,
                       "options": options, "status": "unresolved"}
            first, second = options[:2]
            if ((first["prose_votes"] > 0 and second["prose_votes"] == 0)
                    or (second["prose_votes"] == 0 and first["prose_votes"] == 0
                        and first["formula_votes"] > 0 and second["formula_votes"] == 0)):
                ranking.update(status="suggested", label=first["label"], latex=first["latex"])
            rankings.append(ranking)
        if rankings and self.assistant:
            first = rankings[0]
            options = [item["latex"] for item in first["options"]]
            evidence = {"prose": prose, "nearby_formulas": [row["latex"][:400] for row in nearby if row["latex"]],
                        "base": first["base"], "role": first["role"]}
            first["ai_review"] = self.assistant.choose(png(case["image"]), options, evidence)
        return rankings
