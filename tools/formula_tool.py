#!/usr/bin/env python3
"""Read and review a formula crop or classify page blocks with local models."""
import argparse
import base64
from contextlib import redirect_stdout
import hashlib
from html import escape
from io import BytesIO
import json
import os
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory
from time import monotonic
import urllib.request
from urllib.parse import urlsplit, urlunsplit

from PIL import Image, ImageDraw

sys.path.insert(0, str(Path(__file__).resolve().parents[1]))


def page_image(path, page, dpi):
    if path.suffix.lower() == ".pdf":
        with TemporaryDirectory(prefix="yagf-page-") as directory:
            rendered = Path(directory) / "page"
            subprocess.run(["pdftoppm", "-f", str(page), "-l", str(page), "-r", str(dpi),
                            "-png", "-singlefile", str(path.resolve()), str(rendered)],
                           check=True, capture_output=True, timeout=90)
            return page_image(rendered.with_suffix(".png"), 1, dpi)
    if page != 1:
        raise ValueError("--page is available for PDF input")
    with Image.open(path) as image:
        if max(image.size) > 20000 or image.width * image.height > 80_000_000:
            raise ValueError("Page exceeds the supported image dimensions")
        rgba = image.convert("RGBA")
        white = Image.new("RGB", image.size, "white")
        white.paste(rgba, mask=rgba.getchannel("A"))
        return white


def png(image):
    data = BytesIO()
    image.save(data, "PNG")
    return data.getvalue()


class UniMERNetReader:
    model = "UniMERNet"

    def __init__(self, source, weights, threads, crop_timeout, max_tokens):
        import numpy as np
        import torch
        from unimernet_ocr import decode, recover_display_formula

        sys.path.insert(0, str(Path(source).resolve()))
        from mineru.model.mfr.unimernet.unimernet_hf import UnimernetModel

        torch.set_num_threads(threads)
        torch.set_num_interop_threads(1)
        self.model_instance = UnimernetModel.from_pretrained(str(weights), local_files_only=True).eval()
        self.np, self.torch, self.decode = np, torch, decode
        self.recover_display_formula = recover_display_formula
        self.crop_timeout, self.max_tokens = crop_timeout, max_tokens

    def read(self, image):
        with self.torch.inference_mode():
            view = self.model_instance.transform(self.np.asarray(image))
            latex = self.decode(self.model_instance, [view], self.crop_timeout, self.max_tokens)[0]
            return latex or self.recover_display_formula(image, self.model_instance, (0, 0, *image.size),
                                                         monotonic() + self.crop_timeout,
                                                         self.crop_timeout, self.max_tokens)

    def read_detail(self, image, enlarged=False):
        transform = self.model_instance.transform
        if enlarged:
            transform = type(transform)(image_size=(256, 896))
        with self.torch.inference_mode():
            view = transform(self.np.asarray(image.convert('RGB')))
            return self.decode(self.model_instance, [view], self.crop_timeout, self.max_tokens)[0]

    def read_rows(self, images):
        with self.torch.inference_mode():
            views = [self.model_instance.transform(self.np.asarray(image.convert('RGB'))) for image in images]
            return self.decode(self.model_instance, views, self.crop_timeout, self.max_tokens)


class PaddleReader:
    model = "PP-FormulaNet_plus-L"

    def __init__(self, weights, threads):
        from service.server import FormulaNetBackend
        self.backend = FormulaNetBackend(str(weights), threads=threads)

    def read(self, image):
        result = self.backend.recognize(png(image), *image.size, "auto")
        return result[0]["text"] if result else ""


class GraniteReader:
    def __init__(self, url):
        parsed = urlsplit(url)
        if (parsed.scheme not in ('http', 'https') or not parsed.hostname or parsed.username or
                parsed.password or parsed.query or parsed.fragment):
            raise ValueError('Use a YAGF Granite worker URL without credentials, query or fragment')
        path = parsed.path.rstrip('/').removesuffix('/v1') + '/v1/'
        self.endpoint = urlunsplit((parsed.scheme, parsed.netloc, path, '', ''))
        self.token = os.getenv('YAGF_OCR_TOKEN', '')
        health = self.request('health')
        self.model = health.get('model')
        if (health.get('protocol') != 'yagf-ocr/1' or health.get('engine_id') != 'granite-docling' or
                not self.model or 'formula' not in health.get('tasks', [])):
            raise ValueError('Expected a YAGF companion worker serving Granite Docling V2')

    def request(self, route, payload=None):
        class NoRedirect(urllib.request.HTTPRedirectHandler):
            def redirect_request(self, *_args, **_kwargs):
                return None

        headers = {'Content-Type': 'application/json'}
        if self.token:
            headers['Authorization'] = 'Bearer ' + self.token
        data = json.dumps(payload).encode() if payload is not None else None
        request = urllib.request.Request(self.endpoint + route, data, headers)
        with urllib.request.build_opener(NoRedirect).open(request, timeout=180) as response:
            data = response.read(8 * 1024 * 1024 + 1)
        if len(data) > 8 * 1024 * 1024:
            raise ValueError('Granite Docling response exceeds the size limit')
        result = json.loads(data)
        if not isinstance(result, dict):
            raise ValueError('Invalid Granite Docling response')
        return result

    def read(self, image):
        result = self.request('recognize', {
            'protocol': 'yagf-ocr/1', 'language': 'auto', 'task': 'formula', 'page_number': 1,
            'model': self.model, 'image_png': base64.b64encode(png(image)).decode('ascii'),
        })
        output = result.get('recognition')
        formulas = output.get('formulas') if isinstance(output, dict) else None
        if (result.get('protocol') != 'yagf-ocr/1' or result.get('engine_id') != 'granite-docling' or
                not isinstance(formulas, list) or len(formulas) != 1 or not isinstance(formulas[0], dict) or
                not isinstance(formulas[0].get('latex'), str)):
            raise ValueError('Invalid or ambiguous Granite Docling formula response')
        return formulas[0]['latex']


def reader_for(args):
    if args.engine == "granite":
        if not args.granite_url:
            raise ValueError("Set --granite-url or YAGF_GRANITE_URL to the YAGF worker URL")
        return GraniteReader(args.granite_url)
    if args.engine == "paddle":
        if not args.paddle_model:
            raise ValueError("Set --paddle-model or YAGF_FORMULANET_MODEL")
        return PaddleReader(args.paddle_model, args.threads)
    if not args.unimernet_source or not args.unimernet_weights:
        raise ValueError("Set YAGF_UNIMERNET_SOURCE and YAGF_UNIMERNET_WEIGHTS or pass their paths")
    return UniMERNetReader(args.unimernet_source, args.unimernet_weights, args.threads,
                           args.crop_timeout, args.max_tokens)


def read_formula(reader, image):
    latex = reader.read(image).strip()
    if not latex or len(latex) > 65536:
        raise ValueError("Reader did not return a complete formula")
    return latex


def xyxy(box):
    x, y, width, height = box
    return x, y, x + width, y + height


def formula_crop(image, box):
    x, y, right, bottom = box
    if not (0 <= x < right <= image.width and 0 <= y < bottom <= image.height):
        raise ValueError("Formula box is outside the rendered page")
    return image.crop(box)


def review_page(image, page, files, katex):
    from benchmark_formula_symbols import render_mathml

    readings = [json.loads(path.read_text()) for path in files]
    box = readings[0]["box"]
    crop = formula_crop(image, xyxy(box))
    digest = hashlib.sha256(crop.tobytes()).hexdigest()
    if any(row["page"] != page or row["box"] != box or row.get("crop_sha256") != digest
           for row in readings):
        raise ValueError("Every reading must describe the same crop in the supplied image or PDF page")
    options = []
    for row in readings:
        if row.get("latex"):
            options.append(row)
        ai = row.get("ai_review", {})
        if ai.get("latex"):
            options.append({**ai, "model": f'AI reread ({ai["model"]})'})
        for candidate in row.get('crop_retry', {}).get('candidates', []):
            options.append({**candidate, 'model': f'{row["model"]} ({candidate["method"]})'})
    if not options:
        raise ValueError("There are no complete formula readings to review")
    renderings = render_mathml((row["latex"] for row in options), katex)
    cards = []
    for row in options:
        latex = row["latex"]
        model = escape(row["model"])
        markup = renderings[latex] or "<p>This reading could not be rendered.</p>"
        reason = f'<p>{escape(row["reason"])}</p>' if row.get("reason") else ""
        cards.append(f'<section><h2>{model}</h2><div class="rendering">{markup}</div>'
                     f'{reason}<label>LaTeX<textarea spellcheck="false">{escape(latex)}</textarea></label></section>')
    encoded = base64.b64encode(png(crop)).decode("ascii")
    return f"""<!doctype html>
<html lang="en"><meta charset="utf-8">
<meta http-equiv="Content-Security-Policy" content="default-src 'none'; img-src data:; style-src 'unsafe-inline'">
<meta name="viewport" content="width=device-width,initial-scale=1">
<title>Formula review</title>
<style>
body {{ margin: 2rem auto; max-width: 100rem; padding: 0 1rem; color: #20242c; font: 1rem system-ui; }}
main {{ display: grid; grid-template-columns: repeat(auto-fit,minmax(min(20rem,100%),1fr)); gap: 1rem; }}
section {{ min-width: 0; padding: 1rem; border: 1px solid #ccd0d7; border-radius: .5rem; }}
h2 {{ margin-top: 0; font-size: 1rem; }}
img {{ display: block; max-width: 100%; }}
.rendering {{ overflow: auto; margin-bottom: 1rem; padding: .75rem 0; font-size: 1.35rem; }}
textarea {{ box-sizing: border-box; width: 100%; min-height: 8rem; margin-top: .4rem; font: 1rem monospace; }}
</style>
<h1>Formula review</h1>
<main><section><h2>Scan</h2><img alt="Selected formula" src="data:image/png;base64,{encoded}"></section>
{''.join(cards)}</main></html>
"""


def contained_fraction(inner, outer):
    left, top, right, bottom = xyxy(inner)
    x, y, r, b = xyxy(outer)
    shared = max(0, min(right, r) - max(left, x)) * max(0, min(bottom, b) - max(top, y))
    return shared / (inner[2] * inner[3])


def classify_blocks(areas):
    content = {"display_formula": "math", "inline_formula": "math", "table": "table"}
    blocks = []
    for area in areas:
        block = dict(area)
        block["content"] = content.get(block["label"], block.pop("type"))
        blocks.append(block)
    text = [block for block in blocks if block["content"] == "text"
            and block["label"] not in {"formula_number", "number"}]
    for block in blocks:
        if block["label"] != "inline_formula":
            continue
        parents = [parent for parent in text if contained_fraction(block["box"], parent["box"]) >= .8]
        if parents:
            # Assign the inline equation to the most specific containing text region.
            parent = min(parents, key=lambda item: item["box"][2] * item["box"][3])
            parent["content"] = "mixed"
            block["parent_id"] = parent["id"]
    return blocks


def transcribe_blocks(image, blocks, reader, language):
    inline = {}
    for block in blocks:
        if "parent_id" in block:
            inline.setdefault(block["parent_id"], []).append(block["box"])
    for block in blocks:
        if block["content"] not in {"math", "text", "mixed"}:
            continue
        box = xyxy(block["box"])
        crop = image.crop(box)
        try:
            if block["content"] == "math":
                block["latex"] = read_formula(reader, crop)
                continue
            for region in inline.get(block["id"], ()):
                x, y, right, bottom = xyxy(region)
                ImageDraw.Draw(crop).rectangle((x - box[0], y - box[1],
                                                right - box[0] - 1, bottom - box[1] - 1), fill="white")
            command = ["tesseract", "stdin", "stdout", "-l", language, "--psm", "6"]
            result = subprocess.run(command, input=png(crop), capture_output=True, check=True, timeout=60)
            block["text"] = result.stdout.decode("utf-8").strip()
        except (RuntimeError, ValueError, OSError, subprocess.SubprocessError) as error:
            block["error"] = str(error) or type(error).__name__


def add_reader_options(parser):
    parser.add_argument("--engine", choices=["unimernet", "paddle", "granite"], default="unimernet")
    parser.add_argument("--unimernet-source", default=os.getenv("YAGF_UNIMERNET_SOURCE"))
    parser.add_argument("--unimernet-weights", default=os.getenv("YAGF_UNIMERNET_WEIGHTS"))
    parser.add_argument("--paddle-model", default=os.getenv("YAGF_FORMULANET_MODEL"))
    parser.add_argument("--granite-url", default=os.getenv("YAGF_GRANITE_URL"))
    parser.add_argument("--threads", type=int, default=2)
    parser.add_argument("--crop-timeout", type=float, default=40, help="UniMERNet decoder limit in seconds")
    parser.add_argument("--max-tokens", type=int, default=256, help="UniMERNet decoder token limit")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest="command", required=True)
    read = commands.add_parser("read", help="Return LaTeX for a single formula")
    layout = commands.add_parser("layout", help="Identify the content and bounds of page blocks")
    review = commands.add_parser("review", help="Show the source crop and rendered LaTeX readings side by side")
    book = commands.add_parser("book", help="Learn small script glyphs and reread formulas from the same book")
    for command in (read, layout, review):
        command.add_argument("input", type=Path, help="Image or PDF")
        command.add_argument("--page", type=int, default=1, help="One-based PDF page number")
        command.add_argument("--dpi", type=int, default=300, help="PDF render resolution")
    for command in (read, layout, book):
        add_reader_options(command)
    book.add_argument("manifest", type=Path, help="JSON with the pages and optional verified readings of one book")
    book.add_argument("output", type=Path, help="Save both passes and glyph evidence as JSON")
    book.add_argument("--katex", type=Path, required=True, help="Local KaTeX JavaScript bundle")
    book.add_argument("--layout-model", type=Path, default=os.getenv("YAGF_LAYOUT_MODEL"))
    book.add_argument("--threshold", type=float, default=.5)
    book.add_argument("--agreement", type=Path,
                      help="Use a different engine's first pass to corroborate small symbols on the original scan")
    book.add_argument("--first-pass", type=Path, help="Reuse this engine's first-pass report")
    book.add_argument("--restore-strokes", action="store_true",
                      help="Fit a local glyph restoration model and try its reconstructed image")
    book.add_argument("--rank-context", action="store_true", help="Rank close visual matches using nearby notation")
    book.add_argument("--context-language", help="Also OCR nearby prose locally with this Tesseract language")
    book.add_argument("--ai-endpoint", help="Opt in to sending close alternatives and the source crop for AI ranking")
    book.add_argument("--ai-model", help="Vision model served by --ai-endpoint")
    modes = book.add_mutually_exclusive_group()
    modes.add_argument("--first-pass-only", action="store_true", help="Save first-pass readings and glyph crops")
    modes.add_argument("--compare-glyph-sources", action="store_true",
                       help="Also try subscript-only examples, superscript-only examples and plain upscaling")
    read.add_argument("--box", type=int, nargs=4, metavar=("LEFT", "TOP", "RIGHT", "BOTTOM"))
    read.add_argument("--json", action="store_true", help="Return the LaTeX, model and source rectangle")
    read.add_argument("--ai-context", type=Path, help="Text with surrounding prose and equations for AI review")
    read.add_argument('--retry-detail', action='store_true', help='Reread the PDF crop at twice the render DPI')
    read.add_argument('--compare-reading', type=Path, action='append', default=[],
                      help='Offer another saved reading of the same crop to the AI selector')
    for command in (read, layout):
        command.add_argument("--ai-endpoint", help="Opt in to a vision chat endpoint for a contextual second reading")
        command.add_argument("--ai-model", help="Vision model served by --ai-endpoint")
    layout.add_argument("--layout-model", type=Path, default=os.getenv("YAGF_LAYOUT_MODEL"))
    layout.add_argument("--threshold", type=float, default=.5)
    layout.add_argument("--transcribe", action="store_true", help="Also read text and formula blocks")
    layout.add_argument("--language", default="eng", help="Tesseract language for text blocks")
    review.add_argument("--reading", type=Path, action="append", required=True,
                        help="A JSON reading from the read command")
    review.add_argument("--katex", type=Path, required=True, help="Local KaTeX JavaScript bundle")
    args = parser.parse_args()
    if args.command == "book":
        if min(args.threads, args.crop_timeout, args.max_tokens) <= 0 or not 0 <= args.threshold <= 1:
            parser.error("Book reader limits must be positive and the layout threshold must be between 0 and 1")
        if bool(args.ai_endpoint) != bool(args.ai_model and args.ai_model.strip()):
            parser.error("Use --ai-endpoint and --ai-model together")
        if args.first_pass_only and (args.restore_strokes or args.rank_context or args.context_language
                                     or args.ai_endpoint):
            parser.error("Stroke restoration and contextual ranking are available on the second pass")
        try:
            from book_script_reread import run_book

            with redirect_stdout(sys.stderr):
                run_book(args, reader_for(args))
        except (RuntimeError, ValueError, OSError, ImportError, KeyError, subprocess.SubprocessError) as error:
            parser.exit(1, f"formula_tool: {error}\n")
        return
    if min(args.page, args.dpi) <= 0 or (args.command != "review" and
                                       min(args.threads, args.crop_timeout, args.max_tokens) <= 0):
        parser.error("Page, resolution, thread count and decoder limits must be positive")
    try:
        assistant = None
        if args.command != "review":
            if bool(args.ai_endpoint) != bool(args.ai_model and args.ai_model.strip()):
                parser.error("Use --ai-endpoint and --ai-model together")
            if args.command == "read" and args.ai_context and not args.ai_endpoint:
                parser.error("--ai-context requires an AI endpoint and model")
            if args.command == 'read' and args.compare_reading and not args.ai_endpoint:
                parser.error('--compare-reading requires an AI endpoint and model')
            if args.command == 'read' and args.retry_detail and args.input.suffix.lower() != '.pdf':
                parser.error('--retry-detail needs the source PDF')
            if args.command == "layout" and args.ai_endpoint and not args.transcribe:
                parser.error("AI formula review with layout requires --transcribe")
            if args.ai_endpoint:
                from formula_context import FormulaAssistant
                assistant = FormulaAssistant(args.ai_endpoint, args.ai_model)
        image = page_image(args.input, args.page, args.dpi)
        if args.command == "review":
            print(review_page(image, args.page, args.reading, args.katex), end="")
            return
        # Some model libraries print diagnostics to stdout. Keep output scriptable.
        with redirect_stdout(sys.stderr):
            if args.command == "read":
                box = tuple(args.box) if args.box else (0, 0, *image.size)
                x, y, right, bottom = box
                crop = formula_crop(image, box)
                ai_crop = crop
                reader = reader_for(args)
                result = {"model": reader.model, "page": args.page,
                          "box": [x, y, right - x, bottom - y],
                          "crop_sha256": hashlib.sha256(crop.tobytes()).hexdigest()}
                try:
                    result["latex"] = read_formula(reader, crop)
                except (RuntimeError, ValueError, OSError) as error:
                    if not assistant and not args.retry_detail:
                        raise
                    result["error"] = str(error) or type(error).__name__
                candidates = [result.get('latex', '')]
                if args.retry_detail:
                    from formula_crop_retry import retry_readings
                    from reread_formula_symbols import detail_box
                    detail = page_image(args.input, args.page, args.dpi * 2)
                    high_box = detail_box(box, image.size, detail.size)
                    ai_crop = formula_crop(detail, high_box)
                    retry = retry_readings(reader, ai_crop)
                    retry['detail_box'] = high_box
                    result['crop_retry'] = retry
                    candidates.extend(reading['latex'] for reading in retry['candidates'])
                for path in args.compare_reading:
                    other = json.loads(path.read_text())
                    if any(other.get(key) != result[key] for key in ('page', 'box', 'crop_sha256')):
                        raise ValueError('Compare only saved readings of the same formula crop')
                    if other.get('latex'):
                        candidates.append(other['latex'])
                if assistant:
                    context = ""
                    if args.ai_context:
                        with args.ai_context.open(encoding="utf-8") as stream:
                            context = stream.read(2000)
                    candidates = list(dict.fromkeys(text.strip() for text in candidates if text.strip()))
                    if len(candidates) > 1:
                        result['ai_review'] = assistant.choose(png(ai_crop), candidates, context)
                    else:
                        result['ai_review'] = assistant.reread(png(ai_crop), result.get('latex', ''), context)
            else:
                from service.layout_server import MODEL_ID, OnnxLayout
                if not args.layout_model:
                    raise ValueError("Set --layout-model or YAGF_LAYOUT_MODEL")
                if not 0 <= args.threshold <= 1:
                    raise ValueError("--threshold must be between 0 and 1")
                detector = OnnxLayout(args.layout_model, args.threads)
                blocks = classify_blocks(detector.detect(png(image), *image.size, args.threshold))
                if args.transcribe and blocks:
                    reader = reader_for(args) if any(block["content"] == "math" for block in blocks) else None
                    transcribe_blocks(image, blocks, reader, args.language)
                if assistant:
                    from formula_context import page_context
                    ordered = sorted(blocks, key=lambda block: block.get("order", 0))
                    by_id = {block["id"]: block for block in ordered}
                    for index, block in enumerate(ordered):
                        if block["content"] == "math":
                            crop = formula_crop(image, xyxy(block["box"]))
                            block["ai_review"] = assistant.reread(png(crop), block.get("latex", ""),
                                                                  page_context(ordered, index, by_id))
                result = {"model": MODEL_ID, "page": args.page, "width": image.width,
                          "height": image.height, "box_format": "xywh", "blocks": blocks}
        if args.command == "read" and not args.json and not assistant and not args.retry_detail:
            print(result["latex"])
        else:
            print(json.dumps(result, ensure_ascii=False, indent=2))
    except (RuntimeError, ValueError, OSError, ImportError, KeyError, subprocess.SubprocessError) as error:
        parser.exit(1, f"formula_tool: {error}\n")


if __name__ == "__main__":
    main()
