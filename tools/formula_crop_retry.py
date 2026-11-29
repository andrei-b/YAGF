"""Read high-resolution alternatives without altering the primary formula."""
from PIL import ImageOps

from unimernet_ocr import complete_latex, reassemble_display_rows, separate_display_rows


def tight_formula_crop(image):
    gray = image.convert('L')
    mask = ImageOps.invert(gray).point(lambda value: 255 if value >= 90 else 0)
    ink = mask.getbbox()
    if ink is None:
        return image, (0, 0, *image.size), False
    left, top, right, bottom = ink
    vertical_edge = top == 0 or bottom == image.height
    margin = max(5, min(16, (bottom - top) // 12))
    bounds = (max(0, left - margin), max(0, top - margin),
              min(image.width, right + margin), min(image.height, bottom + margin))
    return image.crop(bounds), bounds, vertical_edge


def retry_readings(reader, image, *, rows=True, enlarged=True):
    tight, bounds, vertical_edge = tight_formula_crop(image)
    result = {'tight_box': list(bounds), 'ink_touches_vertical_edge': vertical_edge, 'candidates': []}
    raw_read = getattr(reader, 'read_detail', None)
    if raw_read is None:
        raw_read = reader.read

    def add(mode, read):
        try:
            latex = read()
        except (OSError, RuntimeError, ValueError) as error:
            result.setdefault('errors', {})[mode] = str(error) or type(error).__name__
            return
        latex = latex.strip()
        if len(latex) <= 65536 and complete_latex(latex):
            result['candidates'].append({'method': mode, 'latex': latex})

    add('detail', lambda: raw_read(tight))
    if enlarged and hasattr(reader, 'read_detail'):
        add('detail-enlarged', lambda: reader.read_detail(tight, enlarged=True))
    if rows and not vertical_edge:
        boxes = separate_display_rows(tight.convert('L'), (0, 0, *tight.size), preserve_all=True)
        result['row_count'] = len(boxes)
        if len(boxes) >= 2:
            crops = [tight.crop(box) for box in boxes]
            read_batch = getattr(reader, 'read_rows', None)
            add('detail-rows', lambda: reassemble_display_rows(
                read_batch(crops) if read_batch else [raw_read(crop) for crop in crops]))
    return result
