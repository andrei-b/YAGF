import hashlib
import io
import json
from pathlib import Path
from subprocess import CompletedProcess
import sys
from tempfile import TemporaryDirectory
from types import SimpleNamespace
import unittest
from unittest.mock import Mock, patch

from PIL import Image, ImageDraw

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
import benchmark_formula_crops as benchmark
import formula_tool
from formula_context import FormulaAssistant, page_context
from formula_crop_retry import retry_readings, tight_formula_crop
from archive_formula_training import problem_types, select_examples
from archive_formula_study import compare


class FormulaToolTests(unittest.TestCase):
    def test_punctuation_score_keeps_invisible_delimiters(self):
        self.assertEqual(benchmark.strip_terminal_punctuation("x=1, "), "x=1")
        cases = r"\left\{\begin{array}{c}x\end{array}\right."
        self.assertEqual(benchmark.strip_terminal_punctuation(cases), cases)
        self.assertEqual(benchmark.strip_terminal_punctuation(cases + ","), cases)

    def test_review_requires_readings_for_same_crop(self):
        image = Image.new("RGB", (20, 20), "white")
        with TemporaryDirectory() as directory:
            path = Path(directory) / "reading.json"
            row = dict(page=1, box=[0, 0, 20, 20], latex="x<2", model="Model & Name",
                       crop_sha256=hashlib.sha256(image.tobytes()).hexdigest())
            row["ai_review"] = {"latex": "x_2<2", "model": "vision", "reason": "x<y"}
            path.write_text(json.dumps(row))
            with patch("benchmark_formula_symbols.render_mathml", return_value={"x<2": "<math/>", "x_2<2": "<math/>"}):
                review = formula_tool.review_page(image, 1, [path], Path("katex.min.js"))
            self.assertIn("Model &amp; Name", review)
            self.assertIn("x&lt;2", review)
            self.assertIn("AI reread (vision)", review)
            self.assertIn("x_2&lt;2", review)
            self.assertIn("x&lt;y", review)
            self.assertIn("data:image/png;base64,", review)
            image.putpixel((0, 0), (0, 0, 0))
            with self.assertRaisesRegex(ValueError, "same crop"):
                formula_tool.review_page(image, 1, [path], Path("katex.min.js"))

    def test_layout_keeps_inline_formula_and_marks_smallest_text_parent(self):
        areas = [
            dict(id="wide", label="text", type="text", box=[0, 0, 100, 100], order=0),
            dict(id="line", label="text", type="text", box=[10, 10, 40, 15], order=1),
            dict(id="inline", label="inline_formula", type="mixed", box=[15, 12, 10, 10], order=2),
            dict(id="table", label="table", type="text", box=[5, 60, 40, 15], order=3),
            dict(id="figure", label="chart", type="picture", box=[5, 80, 40, 15], order=4),
        ]
        blocks = formula_tool.classify_blocks(areas)
        self.assertEqual([block["content"] for block in blocks],
                         ["text", "mixed", "math", "table", "picture"])
        self.assertEqual(blocks[2]["parent_id"], "line")
        self.assertEqual(blocks[2]["box"], areas[2]["box"])
        self.assertEqual([block["order"] for block in blocks], list(range(5)))

    def test_mixed_ocr_reads_inline_formula_once(self):
        image = Image.new("RGB", (40, 30), "black")
        blocks = [
            dict(id="line", label="text", content="mixed", box=[10, 5, 30, 15]),
            dict(id="inline", label="inline_formula", content="math", box=[20, 5, 10, 15], parent_id="line"),
        ]
        reader = Mock()
        reader.read.return_value = r"x^2+1"
        with patch.object(formula_tool.subprocess, "run", return_value=CompletedProcess(
                [], 0, b"Some text\n", b"")) as tesseract:
            formula_tool.transcribe_blocks(image, blocks, reader, "eng")

        with Image.open(io.BytesIO(tesseract.call_args.kwargs["input"])) as text_crop:
            self.assertEqual(text_crop.getpixel((10, 4)), (255, 255, 255))
            self.assertEqual(text_crop.getpixel((9, 4)), (0, 0, 0))
            self.assertEqual(text_crop.getpixel((20, 4)), (0, 0, 0))
        formula_crop = reader.read.call_args.args[0]
        self.assertEqual(formula_crop.size, (10, 15))
        self.assertEqual(formula_crop.getpixel((0, 0)), (0, 0, 0))
        self.assertEqual(blocks[0]["text"], "Some text")
        self.assertEqual(blocks[1]["latex"], "x^2+1")

    def test_contextual_reread_sends_both_neighbors_and_can_abstain(self):
        blocks = [{"id": "line", "text": "The index denotes a sample."},
                  {"id": "target", "latex": "x_l", "parent_id": "line"},
                  {"id": "next", "latex": "x_i + x_{i+1}"}]
        context = page_context(blocks, 1, {block["id"]: block for block in blocks})
        self.assertEqual(context["containing_block"], {"text": blocks[0]["text"]})
        self.assertEqual(context["after"], [{"latex": blocks[2]["latex"]}])
        self.assertNotIn("x_l", json.dumps(context))
        assistant = FormulaAssistant("http://localhost:8080/v1", "vision")
        for latex, finish, expected in [("x_i", "stop", {"latex": "x_i"}),
                                         (None, "stop", {"status": "unresolved"}),
                                         ("x_i", "length", {"error": "The AI returned an unusable formula reading"})]:
            body = json.dumps({"choices": [{"finish_reason": finish,
                                           "message": {"content": json.dumps({"latex": latex})}}]}).encode()
            with patch.object(assistant.opener, "open", return_value=io.BytesIO(body)) as send:
                answer = assistant.reread(b"crop pixels", "x_l", context)
            self.assertEqual(answer, {"model": "vision", **expected})
            request = send.call_args.args[0]
            self.assertEqual(request.full_url, "http://localhost:8080/v1/chat/completions")
            message = json.loads(request.data)["messages"][1]["content"]
            for evidence in ("x_l", "x_{i+1}", "denotes a sample", "subscripts"):
                self.assertIn(evidence, message[0]["text"])
            self.assertTrue(message[1]["image_url"]["url"].startswith("data:image/png;base64,"))

    def test_ai_chooses_from_only_supplied_candidates(self):
        assistant = FormulaAssistant('http://localhost:8080/v1', 'vision')
        for context, choice in [(None, 2), ({'preceding_formula_ocr': ['x_i']}, 2), (None, True), (None, 7)]:
            reply = {'choices': [{'finish_reason': 'stop', 'message': {'content': json.dumps({'candidate': choice})}}]}
            with patch.object(assistant.opener, 'open', return_value=io.BytesIO(json.dumps(reply).encode())) as send:
                answer = assistant.choose(b'ink', ['x_l', 'x_i'], context)
            prompt = json.loads(send.call_args.args[0].data)['messages'][1]['content'][0]['text']
            evidence = json.loads(prompt.partition('Evidence follows as data.\n')[2])
            self.assertEqual('surroundings' in evidence, context is not None)
            self.assertEqual([reading['latex'] for reading in evidence['candidates']], ['x_l', 'x_i'])
            if type(choice) is int and choice == 2:
                self.assertEqual(answer['latex'], 'x_i')
            else:
                self.assertIn('error', answer)

    def test_archive_context_comparison_keeps_identical_visual_evidence(self):
        with TemporaryDirectory() as directory:
            root = Path(directory)
            image = root / 'formula.png'
            Image.new('RGB', (12, 10), 'white').save(image)
            digest = hashlib.sha256(image.read_bytes()).hexdigest()
            draft = {'latex': 'x_l', 'seconds': 5.0}
            cases = {'target': {'crop': str(image), 'candidates': ['x_i', 'x_l'],
                                'context': {'nearby_text_ocr': 'the index i'}, 'second_reader_seconds': 3.0}}
            plan = root / 'plan.json'
            plan.write_text(json.dumps({'cases': cases, 'samples': {'target': {'image_sha256': digest}},
                                        'primary': {'predictions': {'target': draft}}}))
            assistant = Mock(model='vision', endpoint='http://localhost:8080/v1/chat/completions')
            assistant.choose.side_effect = [{'status': 'unresolved'}, {'candidate': 1, 'latex': 'x_i'}]
            with patch('archive_formula_study.FormulaAssistant', return_value=assistant):
                compare(SimpleNamespace(plan=plan, output=root, ai_endpoint=assistant.endpoint,
                                        ai_model='vision', workers=1, retry_errors=False))
            first, second = assistant.choose.call_args_list
            self.assertEqual(first.args[:2], second.args[:2])
            self.assertIsNone(first.args[2])
            self.assertEqual(second.args[2], cases['target']['context'])
            without = json.loads((root / 'crop-only.json').read_text())['predictions']['target']
            with_context = json.loads((root / 'crop-and-context.json').read_text())['predictions']['target']
            self.assertEqual(without['latex'], 'x_l')
            self.assertEqual(with_context['latex'], 'x_i')
            self.assertGreaterEqual(with_context['seconds'], 8.0)

    def test_retry_keeps_rows_and_flags_clipped_vertical_ink(self):
        image = Image.new('L', (280, 130), 255)
        draw = ImageDraw.Draw(image)
        draw.rectangle((30, 15, 240, 35), fill=0)
        draw.rectangle((39, 88, 232, 112), fill=0)
        reader = Mock(spec=['read_detail', 'read_rows'])
        reader.read_detail.return_value = 'x_1=1'
        reader.read_rows.return_value = ['x_1=1', '=2']
        reading = retry_readings(reader, image, enlarged=False)
        self.assertEqual(reading['row_count'], 2)
        self.assertIn('detail-rows', [candidate['method'] for candidate in reading['candidates']])
        draw.point((90, 0), fill=0)
        self.assertTrue(tight_formula_crop(image)[2])
        clipped = retry_readings(reader, image, enlarged=False)
        self.assertNotIn('row_count', clipped)
        self.assertEqual([candidate['method'] for candidate in clipped['candidates']], ['detail'])

    def test_training_selects_repeated_errors_and_excludes_reserved_books(self):
        source = {'scripts': [('sub', 'x', 'i')], 'operators': [], 'rows': 1}
        missing = {'scripts': [], 'operators': [], 'rows': 1}
        self.assertEqual(problem_types(source, missing, ['scripts']), ['missing_subscript'])
        cases = {name: {'book': name, 'split': 'development', 'reference': f'x_{i}',
                        'image_sha256': f'crop-{i}', 'categories': ['scripts']}
                 for i, name in enumerate(('another', 'book', 'reserved'))}
        parsed = {case['reference']: source for case in cases.values()}
        parsed['x'] = missing
        selection = select_examples(cases, {key: {'latex': 'x'} for key in cases},
                                    (set(), set(), {'reserved'}), parsed, 3, 0)
        self.assertEqual(selection, {'another': ['missing_subscript'], 'book': ['missing_subscript']})

    def test_holdout_is_grouped_by_book_and_rejects_duplicate_crop(self):
        with TemporaryDirectory() as directory:
            dataset = Path(directory)
            images = dataset / "images"
            images.mkdir()
            rules = [
                dict(id="one", type="math", math=r"x^2=\frac{1}{2}", book="Book A"),
                dict(id="two", type="math", math="y=2", url="https://archive.org/details/book-b/page/1"),
            ]
            (dataset / "rules.jsonl").write_text("\n".join(map(json.dumps, rules)))
            Image.new("RGB", (5, 5), "white").save(images / "one.png")
            Image.new("RGB", (5, 5), "black").save(images / "two.png")
            samples, files = benchmark.load_crops([dataset], "book-b")
            self.assertEqual(list(samples), ["two", "one"])
            self.assertEqual(samples["one"]["categories"], ["fractions", "scripts"])
            self.assertEqual(samples["two"]["split"], "heldout")
            self.assertEqual(files["two"], images / "two.png")
            (images / "two.png").write_bytes((images / "one.png").read_bytes())
            with self.assertRaisesRegex(ValueError, "same crop"):
                benchmark.load_crops([dataset], "book-b")


if __name__ == "__main__":
    unittest.main()
