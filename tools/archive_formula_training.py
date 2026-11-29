#!/usr/bin/env python3
"""Build a verified training manifest around errors recurring across scanned books."""
import argparse
from collections import Counter, defaultdict
import hashlib
import json
import os
from pathlib import Path
import re
import sys
import xml.etree.ElementTree as ET

from benchmark_formula_crops import load_crops, source_book, strip_terminal_punctuation
from benchmark_formula_symbols import notation, render_mathml, symbols
from benchmark_old_scans_math import write_json


def canonical_label(latex):
    latex = strip_terminal_punctuation(latex.strip())
    latex = re.sub(r'\\(?:begin|end)\{(?:equation\*?|displaymath)\}', '', latex).strip()
    for left, right in ((r'\[', r'\]'), (r'\(', r'\)'), ('$$', '$$'), ('$', '$')):
        if latex.startswith(left) and latex.endswith(right):
            latex = latex[len(left):-len(right)]
            break
    return re.sub(r'\s+|[{}]', '', latex)


def shape(markup):
    if not markup:
        return None
    root = ET.fromstring(markup).find('.//{*}semantics')[0]
    value = symbols(markup)
    value['rows'] = max((sum(child.tag.rsplit('}', 1)[-1] == 'mtr' for child in table)
                         for table in root.iterfind('.//{*}mtable')), default=1)
    if root.tag.rsplit('}', 1)[-1] == 'mtable':
        value['rows'] = max(value['rows'], len(root))
    operators = {'∫', '∬', '∭', '∮', '∑', '∏', 'lim', 'limsup', 'liminf'}
    with_limits = {'msub', 'msup', 'msubsup', 'munder', 'mover', 'munderover'}
    value['limits'] = sum(len(node) - 1 for node in root.iter()
                          if node.tag.rsplit('}', 1)[-1] in with_limits and len(node) > 1
                          and notation(node[0]) in operators)
    return value


def problem_types(reference, prediction, categories):
    result = []
    if prediction is None:
        return ['unreadable']
    if 'multiline' in categories and reference['rows'] > prediction['rows']:
        result.append('missing_rows')
    if reference.get('limits', 0) > prediction.get('limits', 0):
        result.append('missing_limits')
    for script, label in (('sub', 'subscript'), ('sup', 'superscript')):
        wanted = [value for value in reference['scripts'] if value[0] == script]
        actual = [value for value in prediction['scripts'] if value[0] == script]
        if len(wanted) > len(actual):
            result.append('missing_' + label)
        elif wanted != actual:
            result.append('wrong_' + label)
    if reference['operators'] != prediction['operators']:
        result.append('operator')
    return result


def reserved(directories):
    images, labels, books = set(), set(), set()
    for directory in directories:
        for line in (directory / 'rules.jsonl').read_text().splitlines():
            if not line.strip():
                continue
            row = json.loads(line)
            name = row['id']
            if Path(name).name != name or name in ('.', '..', ''):
                raise ValueError('Invalid reserved crop ID')
            image = directory / 'images' / f'{name}.png'
            with image.open('rb') as stream:
                images.add(hashlib.file_digest(stream, 'sha256').hexdigest())
            labels.add(canonical_label(row['math']))
            if book := source_book(row):
                books.add(book)
    return images, labels, books


def select_examples(samples, predictions, blocked, parsed, cap, controls):
    blocked_images, blocked_labels, blocked_books = blocked
    pool, clean = defaultdict(list), []
    for key, sample in sorted(samples.items()):
        label = canonical_label(sample['reference'])
        if (sample['split'] == 'heldout' or sample['book'] in blocked_books or
                sample['image_sha256'] in blocked_images or label in blocked_labels):
            continue
        reference = parsed[sample['reference']]
        if reference is None:
            continue
        value = predictions[key].get('latex', '')
        issues = problem_types(reference, parsed[value], sample['categories'])
        if issues:
            for issue in issues:
                pool[issue].append(key)
        elif label == canonical_label(value):
            clean.append(key)

    selected, seen_labels, seen_images = {}, set(blocked_labels), set(blocked_images)

    def add(key, issue):
        if key in selected:
            selected[key].append(issue)
            return True
        sample = samples[key]
        label, digest = canonical_label(sample['reference']), sample['image_sha256']
        if label in seen_labels or digest in seen_images:
            return False
        seen_labels.add(label)
        seen_images.add(digest)
        selected[key] = [issue]
        return True

    for issue, keys in sorted(pool.items(), key=lambda entry: (len(entry[1]), entry[0])):
        by_book = defaultdict(list)
        for key in keys:
            by_book[samples[key]['book']].append(key)
        if len(by_book) < 2:
            continue
        count = 0
        for offset in range(max(map(len, by_book.values()))):
            for keys_in_book in by_book.values():
                if count == cap:
                    break
                if offset < len(keys_in_book) and add(keys_in_book[offset], issue):
                    count += 1
            if count == cap:
                break
    if not selected:
        raise ValueError('No matching recognition failure recurs across two eligible books')
    represented = Counter()
    for key in sorted(clean, key=lambda k: (samples[k]['book'], k)):
        book = samples[key]['book']
        if sum(represented.values()) >= controls:
            break
        if represented[book] < 2 and add(key, 'correct_control'):
            represented[book] += 1
    return selected


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('output', type=Path, help='Training manifest JSON')
    parser.add_argument('--dataset', type=Path, action='append', required=True)
    parser.add_argument('--reserved-dataset', type=Path, action='append', default=[])
    parser.add_argument('--predictions', type=Path, required=True)
    parser.add_argument('--heldout-book', required=True)
    parser.add_argument('--katex', type=Path, required=True)
    parser.add_argument('--per-error', type=int, default=8)
    parser.add_argument('--controls', type=int, default=10)
    args = parser.parse_args()
    if args.per_error < 2 or args.controls < 0:
        parser.error('Use at least two samples per error and a nonnegative control count')
    try:
        samples, paths = load_crops(args.dataset, args.heldout_book)
        run = json.loads(args.predictions.read_text())
        if run['samples'] != samples or run['predictions'].keys() != samples.keys():
            raise ValueError('Predictions must cover the same verified crops, image hashes and book split')
        blocked = reserved(args.reserved_dataset)
        for sample in samples.values():
            if sample['split'] == 'heldout':
                blocked[0].add(sample['image_sha256'])
                blocked[1].add(canonical_label(sample['reference']))
        formulas = [sample['reference'] for sample in samples.values()]
        formulas.extend(row.get('latex', '') for row in run['predictions'].values())
        parsed = {latex: shape(markup) for latex, markup in render_mathml(formulas, args.katex).items()}
        selection = select_examples(samples, run['predictions'], blocked, parsed, args.per_error, args.controls)
        args.output.parent.mkdir(parents=True, exist_ok=True)
        rows = [{'image': os.path.relpath(paths[key].resolve(), args.output.parent.resolve()),
                 'latex': samples[key]['reference'], 'split': 'train', 'book': samples[key]['book'],
                 'crop_id': key, 'errors': issues} for key, issues in selection.items()]
        write_json(args.output, rows)
        print(json.dumps({'crops': len(rows), 'books': dict(Counter(row['book'] for row in rows)),
                          'errors': dict(Counter(issue for row in rows for issue in row['errors']))}, indent=2))
    except (OSError, ValueError, KeyError, ET.ParseError) as error:
        parser.exit(1, f'archive_formula_training: {error}\n')


if __name__ == '__main__':
    main()
