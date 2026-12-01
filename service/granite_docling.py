"""Granite Docling V2 inference and conversion from its DocLang output."""

import re
import xml.etree.ElementTree as ET

from optional_backends import add_block, evidence, latex_text, model_spec, page_image, pixel_box


PROMPTS = {'ocr': '<doclang> [<ocr>, <formula>, <layout>]',
           'formula': '<doclang> [<formula>]', 'layout': '<doclang>'}
TEXT = {'text', 'heading', 'list_item', 'footnote', 'page_header', 'page_footer', 'code', 'caption'}
METADATA = {'location', 'head', 'label', 'layer', 'description', 'summary', 'src'}


def element_box(element, width, height):
    locations = element.findall('location')
    if not locations:
        return None
    if len(locations) != 4 or any(n.get('resolution', '512') != '512' or
                                  not re.fullmatch(r'[0-9]{1,3}', n.get('value', '')) for n in locations):
        raise ValueError('Invalid DocLang location tokens')
    coords = [int(n.get('value')) for n in locations]
    left, top, right, bottom = coords
    if not (0 <= left <= right <= 512 and 0 <= top <= bottom <= 512):
        raise ValueError('DocLang coordinates lie outside the page or are reversed')
    # A tiny region can collapse to zero extent on the model's grid.
    return pixel_box(coords, width, height, 512) if left < right and top < bottom else None


def element_text(element, markdown=False):
    parts = [element.text or '']
    for child in element:
        tag = child.tag
        if tag == 'formula':
            if latex := latex_text(element_text(child)):
                parts.append(r'\(' + latex + r'\)')
        elif tag in ('br', 'nl'):
            parts.append('\n')
        elif tag not in METADATA:
            text = element_text(child, markdown)
            if markdown and tag in ('superscript', 'subscript'):
                html_tag = 'sup' if tag == 'superscript' else 'sub'
                text = f'<{html_tag}>{text}</{html_tag}>'
            parts.append(text)
            if tag in ('fcel', 'ecel', 'ched', 'rhed', 'corn', 'srow'):
                parts.append('\t')
        parts.append(child.tail or '')
    return ''.join(parts)


def recognition(backend, raw, width, height, task, page_number):
    if re.search(r'<!\s*(?:DOCTYPE|ENTITY)', raw, re.I):
        raise ValueError('DocLang must not contain a DTD or entity declarations')
    try:
        root = ET.fromstring(raw)
    except ET.ParseError as error:
        raise ValueError('Incomplete or invalid DocLang output') from error
    pending = [(root, 0)]
    count = 0
    while pending:
        element, depth = pending.pop()
        count += 1
        if depth > 64 or count > 50000:
            raise ValueError('DocLang nesting or element count exceeds the limit')
        element.tag = element.tag.removeprefix('{https://www.doclang.ai/ns/v0}')
        if (depth == 0 and element.tag != 'doclang') or (depth and element.tag in ('page_break', 'doclang')):
            raise ValueError('Granite Docling must return one page or crop')
        pending.extend((child, depth + 1) for child in element)
    result = evidence(backend, width, height, task, page_number)
    result['structured_output'] = {'doclang': raw}

    def add_formula(element, inline=False, parent=''):
        latex = latex_text(element_text(element))
        if latex:
            add_block(result, 'inline_formula' if inline else 'formula', latex, element_box(element, width, height))
            result['formulas'][-1]['parent_id'] = parent
        return latex

    if task == 'formula':
        for formula in root.iter('formula'):
            add_formula(formula)
        if len(result['formulas']) != 1:
            raise ValueError('Granite Docling must return one formula for a formula crop')
        return result

    markdown = []
    pending = list(reversed(root))
    while pending:
        element = pending.pop()
        tag = element.tag
        if tag == 'formula':
            latex = add_formula(element)
            if latex:
                markdown.append('$$\n' + latex + '\n$$')
        elif tag in TEXT:
            text = element_text(element)
            box = element_box(element, width, height)
            parent = ''
            if text.strip():
                add_block(result, tag, text, box)
                parent = result['text'][-1]['id']
            for formula in element.iter('formula'):
                add_formula(formula, True, parent)
            if content := element_text(element, markdown=True).strip():
                markdown.append(content)
        elif tag in ('table', 'tabular', 'picture'):
            add_block(result, 'image' if tag == 'picture' else 'table',
                      element_text(element), element_box(element, width, height))
        elif tag not in METADATA:
            pending.extend(reversed(element))
        if task == 'layout' and tag in ('table', 'tabular', 'picture', 'formula'):
            for caption in element.findall('caption'):
                if box := element_box(caption, width, height):
                    add_block(result, 'caption', element_text(caption), box)
    result['markdown'] = '\n\n'.join(markdown)
    return result


def layout_areas(result):
    areas = []
    families = {'text': 'text', 'formulas': 'math', 'tables': 'text', 'figures': 'picture'}
    unlocated_parents = {formula['parent_id'] for formula in result['formulas']
                         if not formula['display'] and 'box' not in formula}
    for key, kind in families.items():
        for item in result[key]:
            if 'box' not in item:
                continue
            label = item.get('type', 'table')
            if key == 'formulas':
                label = 'display_formula' if item['display'] else 'inline_formula'
            area_type = 'mixed' if key == 'text' and item['id'] in unlocated_parents else kind
            areas.append(dict(id=item['id'], label=label, type=area_type, box=item['box'],
                              score=None, order=item['order']))
    if len(areas) > 1000:
        raise ValueError('Too many page areas')
    return sorted(areas, key=lambda area: area['order'])


class TransformersBackend:
    def __init__(self, identifier, model_path, device):
        import torch
        from transformers import AutoModelForImageTextToText, AutoProcessor

        self.profile = model_spec(identifier)['profile']
        self.engine_id, self.language = 'granite-docling', 'auto'
        self.tasks = tuple(PROMPTS)
        self.model = self.profile['model']
        self.device = 'cuda' if device == 'gpu' else device
        if self.device == 'cuda' and not torch.cuda.is_available():
            raise ValueError('CUDA is unavailable in this PyTorch environment. Use --device cpu.')
        self.dtype = torch.float32 if self.device == 'cpu' else (
            torch.bfloat16 if torch.cuda.is_bf16_supported() else torch.float16)
        self.processor = AutoProcessor.from_pretrained(model_path, local_files_only=True)
        self.reader = AutoModelForImageTextToText.from_pretrained(
            model_path, dtype=self.dtype, local_files_only=True).to(self.device).eval()
        self.torch = torch

    def recognize_evidence(self, png, width, height, language, task, page_number):
        if language != 'auto' or task not in self.tasks:
            raise ValueError('Unsupported Granite Docling language or task')
        image = page_image(png, width, height)
        messages = [{'role': 'user', 'content': [{'type': 'image', 'image': image},
                                                  {'type': 'text', 'text': PROMPTS[task]}]}]
        inputs = self.processor.apply_chat_template(messages, add_generation_prompt=True, tokenize=True,
                                                     return_dict=True, return_tensors='pt')
        inputs = inputs.to(self.device, dtype=self.dtype)
        with self.torch.inference_mode():
            output = self.reader.generate(**inputs, max_new_tokens=4096 if task == 'formula' else 16384,
                                          do_sample=False)
        raw = self.processor.decode(output[0, inputs['input_ids'].shape[1]:], skip_special_tokens=False).strip()
        eos = self.processor.tokenizer.eos_token
        if eos and eos != '</doclang>':
            raw = raw.removesuffix(eos).strip()
        return recognition(self, raw, width, height, task, page_number)
