#!/usr/bin/env python3
"""Compare formula selection with and without OCR context on scanned books."""
import argparse
from concurrent.futures import ThreadPoolExecutor
import functools
import hashlib
import json
from pathlib import Path
import subprocess
import sys
from tempfile import TemporaryDirectory
from time import monotonic

from PIL import Image, ImageDraw

from benchmark_formula_crops import load_crops
from benchmark_old_scans_math import write_json
from formula_tool import add_reader_options, png, reader_for, xyxy
from formula_context import FormulaAssistant
from formula_crop_retry import retry_readings
from reread_formula_symbols import detail_box, render


@functools.lru_cache(maxsize=4)
def scanned_page(pdf, page, size):
    with TemporaryDirectory(prefix='yagf-archive-page-') as directory:
        path = Path(directory) / 'page'
        with render(pdf, page, size, path) as image:
            return image.convert('L')


def verified_box(rule, source, crop):
    box = xyxy(rule['source_xywh'])
    left, top, right, bottom = box
    if not (0 <= left < right <= source.width and 0 <= top < bottom <= source.height):
        raise ValueError(f"Source rectangle outside page for {rule['id']}")
    with Image.open(crop) as reference:
        original = source.crop(box)
        if original.size != reference.size or original.tobytes() != reference.convert('L').tobytes():
            raise ValueError(f"Source crop pixels differ for {rule['id']}; check the PDF and base render size")
    return box


def nearby_ocr(page, box, language):
    left, top, right, bottom = box
    margin = max(75, min(175, bottom - top + 40))
    upper, lower = max(0, top - margin), min(page.height, bottom + margin)
    x1, x2 = max(0, left - 400), min(page.width, right + 400)
    excerpt = page.crop((x1, upper, x2, lower))
    ImageDraw.Draw(excerpt).rectangle((left - x1, top - upper, right - x1 - 1, bottom - upper - 1), fill=255)
    process = subprocess.run(['tesseract', 'stdin', 'stdout', '-l', language, '--psm', '6'],
                             input=png(excerpt), capture_output=True, check=True, timeout=35)
    return process.stdout.decode('utf-8').strip()[:1200]


def prepare(args):
    samples, paths = load_crops([args.dataset], args.heldout_book)
    primary, second = (json.loads(path.read_text()) for path in (args.primary, args.second))
    for run in (primary, second):
        if run['samples'] != samples or run['predictions'].keys() != samples.keys():
            raise ValueError('Both runs must cover the same verified source crops')
    rules = {row['id']: row for row in map(json.loads, (args.dataset / 'rules.jsonl').read_text().splitlines())}
    output = {'heldout_book': args.heldout_book, 'samples': samples, 'primary': primary, 'cases': {}}
    archive = args.archive.resolve()
    for index, (key, sample) in enumerate(samples.items(), 1):
        row = rules[key]
        pdf = (archive / row['source_pdf']).resolve()
        pdf.relative_to(archive)
        source = scanned_page(pdf, row['source_page'], args.base_size)
        box = verified_box(row, source, paths[key])
        crop = primary['predictions'][key].get('latex', '').strip()
        other = second['predictions'][key].get('latex', '').strip()
        options = list(dict.fromkeys(text for text in (crop, other) if text))
        if int(sample['image_sha256'][-1], 16) % 2:
            options.reverse()
        before, after = [], []
        for neighbor in rules.values():
            if (neighbor['id'] == key or neighbor['source_pdf'] != row['source_pdf'] or
                    neighbor['source_page'] != row['source_page']):
                continue
            neighbor_y = neighbor['source_xywh'][1]
            reading = primary['predictions'][neighbor['id']].get('latex', '')
            if reading.strip():
                entry = (abs(neighbor_y - box[1]), reading[:400])
                (before if neighbor_y < box[1] else after).append(entry)
        context = {'nearby_text_ocr': nearby_ocr(source, box, args.language) if len(options) > 1 else '',
                   'preceding_formula_ocr': [text for _, text in sorted(before)[:2]],
                   'following_formula_ocr': [text for _, text in sorted(after)[:2]]}
        output['cases'][key] = {'crop': str(paths[key].resolve()), 'candidates': options, 'context': context,
                                'source_pdf': str(pdf), 'source_page': row['source_page'],
                                'base_size': args.base_size, 'box': list(box), 'kind': row.get('kind', ''),
                                'second_reader_seconds': second['predictions'][key]['seconds']}
        print(f'{index}/{len(samples)} prepared {key}', file=sys.stderr)
    args.output.parent.mkdir(parents=True, exist_ok=True)
    write_json(args.output, output)


def compare(args):
    plan = json.loads(args.plan.read_text())
    cases = plan['cases']
    assistant = FormulaAssistant(args.ai_endpoint, args.ai_model)
    with args.plan.open('rb') as stream:
        plan_digest = hashlib.file_digest(stream, 'sha256').hexdigest()
    args.output.mkdir(parents=True, exist_ok=True)
    for arm in ('crop-only', 'crop-and-context'):
        path = args.output / f'{arm}.json'
        model_run = {**plan['primary'], 'label': arm, 'model': assistant.model, 'predictions': {},
                     'study': {'model': assistant.model, 'endpoint': assistant.endpoint, 'plan_sha256': plan_digest}}
        if path.exists():
            previous = json.loads(path.read_text())
            if previous.get('study') != model_run['study']:
                raise ValueError(f'{path} belongs to a different archive study')
            model_run = previous

        def read(key):
            case = cases[key]
            original = plan['primary']['predictions'][key].copy()
            original['seconds'] = round(original['seconds'] + case.get('second_reader_seconds', 0), 3)
            if len(case['candidates']) < 2:
                original['ai_review'] = {'status': 'no_disagreement'}
                return key, original
            with Path(case['crop']).open('rb') as stream:
                if hashlib.file_digest(stream, 'sha256').hexdigest() != plan['samples'][key]['image_sha256']:
                    raise ValueError(f'Archive crop changed for {key}')
            with Image.open(case['crop']) as image:
                payload = png(image.convert('RGB'))
            context = case['context'] if arm == 'crop-and-context' else None
            started = monotonic()
            answer = assistant.choose(payload, case['candidates'], context)
            ai_seconds = round(monotonic() - started, 3)
            original.update(ai_review={**answer, 'seconds': ai_seconds}, seconds=round(original['seconds'] + ai_seconds, 3))
            if answer.get('latex'):
                original.pop('error', None)
                original['latex'] = answer['latex']
            return key, original

        remaining = [key for key in cases if key not in model_run['predictions'] or
                     (args.retry_errors and 'error' in model_run['predictions'][key].get('ai_review', {}))]
        first = next((key for key in remaining if len(cases[key]['candidates']) > 1), None)
        if first is not None:
            key, result = read(first)
            model_run['predictions'][key] = result
            write_json(path, model_run)
            if 'error' in result['ai_review']:
                raise RuntimeError(f"Vision preflight failed for {key}: {result['ai_review']['error']}")
            remaining.remove(first)
        with ThreadPoolExecutor(max_workers=args.workers) as pool:
            for key, result in pool.map(read, remaining):
                model_run['predictions'][key] = result
                write_json(path, model_run)
                print(f"{arm}: {len(model_run['predictions'])}/{len(cases)} {key}", file=sys.stderr, flush=True)


def retry_archive(args):
    plan = json.loads(args.plan.read_text())
    samples, cases = plan['samples'], plan['cases']
    keys = [key for key, case in cases.items()
            if len(case['candidates']) != 1 or case['kind'] == 'multiline']
    # Prioritize the visible row-risk cases; then use disagreements in fixed order.
    keys.sort(key=lambda key: cases[key]['kind'] != 'multiline')
    if args.limit:
        keys = keys[:args.limit]
    args.output.mkdir(parents=True, exist_ok=True)
    reader = reader_for(args)
    evidence = {}
    for index, key in enumerate(keys, 1):
        case = cases[key]
        pdf, page, base_size = Path(case['source_pdf']), case['source_page'], case['base_size']
        base = scanned_page(pdf, page, base_size)
        detail = scanned_page(pdf, page, base_size * 2)
        box = detail_box(case['box'], base.size, detail.size)
        started = monotonic()
        result = retry_readings(reader, detail.crop(box), rows=case['kind'] != 'inline', enlarged=not args.no_enlarged)
        evidence[key] = {**result, 'detail_box': box, 'seconds': round(monotonic() - started, 3)}
        write_json(args.output / 'retry-evidence.json', evidence)
        print(f'{index}/{len(keys)} retried {key}', file=sys.stderr, flush=True)
    for label, method in [('higher-resolution', 'detail'), ('row-aware', 'detail-rows')]:
        predictions = {}
        for key, original in plan['primary']['predictions'].items():
            result = evidence.get(key, {})
            row = original.copy()
            candidates = {candidate['method']: candidate['latex'] for candidate in result.get('candidates', [])}
            if method in candidates:
                row['latex'] = candidates[method]
                row.pop('error', None)
            row['seconds'] = round(row['seconds'] + result.get('seconds', 0), 3)
            predictions[key] = row
        write_json(args.output / f'{label}.json', {**plan['primary'], 'label': label, 'samples': samples,
                                                   'predictions': predictions, 'retry_reader': reader.model})


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    commands = parser.add_subparsers(dest='command', required=True)
    prep = commands.add_parser('prepare', help='Prepare crop evidence and locally OCR adjacent prose')
    prep.add_argument('output', type=Path)
    for key in ('dataset', 'archive', 'primary', 'second'):
        prep.add_argument('--' + key, type=Path, required=True)
    prep.add_argument('--heldout-book', required=True)
    prep.add_argument('--base-size', type=int, default=1500)
    prep.add_argument('--language', default='eng')
    select = commands.add_parser('compare', help='Evaluate a vision selector with and without context')
    select.add_argument('plan', type=Path)
    select.add_argument('output', type=Path)
    select.add_argument('--ai-endpoint', required=True)
    select.add_argument('--ai-model', required=True)
    select.add_argument('--workers', type=int, default=1)
    select.add_argument('--retry-errors', action='store_true', help='Rerun unsuccessful model requests')
    retry = commands.add_parser('retry', help='Reread selected source crops at twice the render resolution')
    retry.add_argument('plan', type=Path)
    retry.add_argument('output', type=Path)
    retry.add_argument('--limit', type=int, default=0, help='Maximum number of eligible crops (0 means all)')
    retry.add_argument('--no-enlarged', action='store_true')
    add_reader_options(retry)
    args = parser.parse_args()
    if ((args.command == 'prepare' and args.base_size <= 0) or (args.command == 'compare' and args.workers <= 0) or
            (args.command == 'retry' and (args.limit < 0 or min(args.threads, args.crop_timeout, args.max_tokens) <= 0))):
        parser.error('Select positive render and reader limits, and a nonnegative retry limit')
    try:
        {'prepare': prepare, 'compare': compare, 'retry': retry_archive}[args.command](args)
    except (ValueError, RuntimeError, OSError, KeyError, ImportError, subprocess.SubprocessError) as error:
        parser.exit(1, f'archive_formula_study: {error}\n')


if __name__ == '__main__':
    main()
