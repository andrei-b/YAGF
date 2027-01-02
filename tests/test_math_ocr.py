import importlib.util
from pathlib import Path
import unittest
from unittest.mock import Mock, patch
import tempfile
import time
import signal
import sys
from types import SimpleNamespace

import numpy as np
from PIL import Image, ImageDraw

spec = importlib.util.spec_from_file_location("math_ocr", Path(__file__).resolve().parents[1] / "tools/math_ocr.py")
math_ocr = importlib.util.module_from_spec(spec)
spec.loader.exec_module(math_ocr)

spec = importlib.util.spec_from_file_location("fastimr_ocr", Path(__file__).resolve().parents[1] / "tools/fastimr_ocr.py")
fastimr_ocr = importlib.util.module_from_spec(spec)
spec.loader.exec_module(fastimr_ocr)


class FastImrFallbackTests(unittest.TestCase):
    def test_fraction_retry_requires_a_rule_and_the_same_reading_at_both_sizes(self):
        image = Image.new("L", (164, 54), 231)
        draw = ImageDraw.Draw(image)
        for box in [(6, 14, 53, 38), (80, 4, 88, 23), (77, 29, 90, 49), (105, 10, 153, 38)]:
            draw.rectangle(box, fill=18)
        text = r"\cos\frac{1}{2}\theta\pi,"
        retry = fastimr_ocr._retry_small_fraction
        read = Mock()
        deadline = time.monotonic()+10
        self.assertIsNone(retry(read, image, deadline))
        draw.rectangle((73, 25, 94, 26), fill=18)
        self.assertIsNone(retry(read, image, time.monotonic()-1))
        read.assert_not_called()
        for second in [None, (text[:-1], .99), (text, .89), ("x=2", .99), (text.replace("2", "3"), .98)]:
            read.side_effect = [(text, .97), second]
            self.assertIsNone(retry(read, image, deadline))
        read.side_effect = [(text, .91), (text, .93)]
        self.assertIsNone(retry(read, image, deadline))
        read.reset_mock()
        read.side_effect = [(text, .91), (text, .98)]
        self.assertEqual(retry(read, image, deadline), (text, .91))
        self.assertEqual([call.args[0].height for call in read.call_args_list], [32, 36])

    def test_confirmed_small_fraction_precedes_slow_page_fallback(self):
        image = Image.new("L", (328, 54), 231)
        draw = ImageDraw.Draw(image)
        for box in [(6, 14, 53, 38), (80, 4, 88, 23), (73, 25, 94, 26),
                    (77, 29, 90, 49), (105, 10, 153, 38), (180, 8, 198, 41)]:
            draw.rectangle(box, fill=18)
        text = r"\cos\frac{1}{2}\theta\pi,"
        weak = SimpleNamespace(latex="x_{i}", confidence=.52, math_score=.94, alternatives=())
        readers = {"inline": SimpleNamespace(recognize_many=lambda crops: [weak, None])}

        class Verifier:
            def printed(self, crop, original):
                return (text, .96) if crop.height in (32, 36) else None

        def retry(path, boxes, entries, pending, *args):
            self.assertEqual(pending, [1])
            self.assertEqual(entries[0]["text"], text)
            entries[1]["error"] = "Formula time budget exhausted"

        spatial = Mock()
        with patch.object(fastimr_ocr, "fallback", side_effect=retry) as fallback:
            first, second = fastimr_ocr.recognize(
                readers, image, [(0, 0, 164, 54), (164, 0, 328, 54)], time.monotonic()+10,
                Path("page.png"), verifier=Verifier(), spatial=spatial)
        fallback.assert_called_once()
        spatial.check.assert_not_called()
        self.assertEqual((first["text"], first["verification"]), (text, "print"))
        self.assertEqual(second["error"], "Formula time budget exhausted")

    def test_confidence_uses_final_choice_and_mask_without_changing_decoder_score(self):
        model = Mock()
        model.estimate.return_value = .46
        image = Image.new("L", (60, 32), 0)
        boxes = [(0, 0, 20, 32), (20, 0, 40, 32), (40, 0, 60, 32)]
        results = [dict(mode="expression", text=r"h\to0", verification="print", confidence=.97),
                   dict(mode="rapid-latex-ocr", text="x"), dict(mode="unchanged")]
        with patch.dict(sys.modules, fastimr=SimpleNamespace(ConfidenceModel=lambda path: model)):
            fastimr_ocr.review_confidences(results, image, boxes, {0: [[0, 0, 4, 32]]}, time.monotonic()+1)
        model.estimate.assert_called_once()
        crop, latex, score = model.estimate.call_args.args
        self.assertEqual((crop.size, crop.getpixel((0, 5)), crop.getpixel((10, 5))), ((20, 32), 255, 0))
        self.assertEqual((latex, score, model.estimate.call_args.kwargs), (r"h\to0", .97, {"verification": "print"}))
        self.assertEqual(results[0]["confidence"], .97)
        self.assertEqual(results[0]["review_confidence"], .46)
        self.assertTrue(all("review_confidence" not in entry for entry in results[1:]))

    def test_review_is_optional_with_an_older_reader_or_exhausted_budget(self):
        model = Mock()
        results = [dict(mode="inline-book", text="x^{2}", confidence=.91)]
        args = results, Image.new("L", (20, 32)), [(0, 0, 20, 32)], {}
        with patch.dict(sys.modules, fastimr=SimpleNamespace()):
            fastimr_ocr.review_confidences(*args, time.monotonic()+1)
        with patch.dict(sys.modules, fastimr=SimpleNamespace(ConfidenceModel=lambda path: model)):
            fastimr_ocr.review_confidences(*args, time.monotonic()-1)
        model.estimate.assert_not_called()
        self.assertNotIn("review_confidence", results[0])

    def test_suspect_glyphs_only_use_the_dedicated_check(self):
        image = Image.new("L", (420, 22), 220)
        boxes = [(i*12, 0, i*12+10, 22) for i in range(35)]
        for box in boxes:
            ImageDraw.Draw(image).rectangle(box, fill=0)
        checked = Mock(side_effect=[(r"\in", .99), (r"\epsilon", .96), None])
        ordinary = []

        def read(images):
            images = list(images)
            ordinary.extend(images)
            return [None for _ in images]

        readers = {"inline": SimpleNamespace(recognize_many=read)}
        results = fastimr_ocr.recognize(readers, image, boxes, time.monotonic()+10,
                                        symbol_crops={2, 31, 33}, symbol_check=checked)
        self.assertEqual(len(ordinary), 32)
        self.assertEqual(checked.call_count, 3)
        self.assertEqual(results[2], dict(text=r"\in", mode="symbol", confidence=.99, box=[24, 0, 10, 22]))
        for index in (31, 33):
            self.assertEqual(results[index]["mode"], "unchanged")
            self.assertNotIn("text", results[index])
            self.assertNotIn("error", results[index])
        # Older installations lack the symbol method. Avoid the normal
        # formula decoder even when every crop in a batch is a single mark.
        skipped, = fastimr_ocr.recognize(readers, image, boxes[:1], time.monotonic()+10,
                                        symbol_crops={0})
        self.assertEqual(skipped["mode"], "unchanged")
        self.assertEqual(len(ordinary), 32)

    def test_single_equation_rows_are_a_fallback_in_mixed_selections(self):
        image = Image.new("L", (200, 36), 255)
        ImageDraw.Draw(image).rectangle((10, 5, 135, 32), fill=0)
        calls = []

        def modern(crops, *, equation_rows=False):
            calls.append(equation_rows)
            return [None for _ in crops]

        reader = SimpleNamespace(recognize_many=modern)
        answer, = fastimr_ocr.recognize({"multiline": reader, "display": reader, "line": reader},
                                        image, [(0, 0, *image.size)], time.monotonic()+10)
        self.assertNotIn("text", answer)
        self.assertEqual(calls, [False, False, False, True])

    def test_only_compatible_display_readers_receive_the_book(self):
        image = Image.new("L", (84, 48), 255)
        ImageDraw.Draw(image).rectangle((16, 20, 45, 28), fill=0)
        observed = []

        def modern(crops, *, book=None):
            observed.append(book)
            return [None for _ in crops]

        def legacy(crops):
            observed.append("legacy")
            return [None for _ in crops]

        book = Mock()
        for read in (modern, legacy):
            readers = {"multiline": SimpleNamespace(recognize_many=modern),
                       "display": SimpleNamespace(recognize_many=read)}
            result, = fastimr_ocr.recognize(readers, image, [(0, 0, *image.size)],
                                            time.monotonic()+10, book=book)
            self.assertNotIn("text", result)
        self.assertEqual(observed, [None, book, None, "legacy"])
        book.recognize.assert_not_called()

    def test_tentative_displays_only_use_the_layout_reader(self):
        factory = Mock(return_value=SimpleNamespace(recognize_many=lambda crops: [None for _ in crops]))
        readers = fastimr_ocr.readers_for(factory, False, display_only=True)
        factory.assert_called_once_with(mode="display")
        image = Image.new("L", (80, 60), 255)
        ImageDraw.Draw(image).rectangle((16, 20, 45, 28), fill=0)
        result = fastimr_ocr.recognize(readers, image, [(0, 0, 80, 60)], time.monotonic()+10)
        self.assertNotIn("text", result[0])

    def test_tentative_displays_use_aligned_ink_and_keep_page_coordinates(self):
        image = Image.new("L", (180, 60), 255)
        ink = ImageDraw.Draw(image)
        for x in (4, 90):
            ink.rectangle((x+10, 15, x+60, 38), fill=0)
        boxes = [(4, 4, 84, 54), (90, 4, 170, 54)]
        seen = []

        def display(crops, *, equation_rows=False):
            self.assertTrue(equation_rows)
            seen.extend(im.size for im in crops)
            return [SimpleNamespace(latex="x=1", confidence=.96), None]

        book = Mock()
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder)
            high = Image.new("L", (160, 100), 255)
            ImageDraw.Draw(high).rectangle((20, 20, 124, 69), fill=0)
            high.save(path / "detail-0.png")
            high.crop((0, 0, 159, 100)).save(path / "detail-1.png")
            result = fastimr_ocr.recognize({"display": SimpleNamespace(recognize_many=display)},
                                            image, boxes, time.monotonic()+10, detail=path, book=book)
        self.assertEqual(seen, [(105, 50), (51, 24)])
        self.assertEqual(result[0]["box"], [4, 4, 80, 50])
        self.assertEqual(result[0]["source_scale"], 2)
        self.assertNotIn("source_scale", result[1])
        self.assertNotIn("text", result[1])
        book.recognize.assert_not_called()

    def test_overlapping_masks_survive_batch_boundaries_and_display_retry(self):
        image = Image.new("L", (52, 30), 255)
        ink = ImageDraw.Draw(image)
        ink.rectangle((10, 5, 15, 23), fill=0)
        ink.rectangle((25, 5, 33, 23), fill=0)
        boxes = [(4, 0, 40, 30)]*33
        masks = {0: [[20, 0, 36, 30]], 32: [[0, 0, 15, 30]]}
        seen, retried = [], []
        reading = SimpleNamespace(latex="x_{2}", confidence=.96, math_score=.98, alternatives=())

        def inline(crops):
            output = []
            for crop in crops:
                output.append(None if len(seen) in masks else reading)
                seen.append(crop.width)
            return output

        def display(model, crop):
            retried.append([crop.getpixel((x, 12)) for x in (9, 25)])
            return "a+b"

        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "page.png"
            image.save(path)
            with patch.dict(sys.modules, {"math_ocr": math_ocr}), \
                    patch.object(math_ocr, "create_model"), \
                    patch.object(math_ocr, "read_split_sequence", side_effect=display):
                result = fastimr_ocr.recognize({"inline": SimpleNamespace(recognize_many=inline)},
                                               image, boxes, time.monotonic()+10, path, masks=masks)
        self.assertEqual(seen, [6] + [24]*31 + [9])
        self.assertEqual(retried, [[0, 255], [255, 0]])
        self.assertEqual([r["text"] for r in result], ["a+b"] + ["x_{2}"]*31 + ["a+b"])
        self.assertEqual(image.getpixel((10, 12)), 0)

    def test_masked_edge_cannot_pull_ink_back_from_a_neighbour(self):
        image = Image.new("L", (48, 48), 255)
        ink = ImageDraw.Draw(image)
        for x in (9, 25):
            ink.rectangle((x, 9, x+2, 39), fill=0)
        box = (4, 12, 44, 36)
        crop = fastimr_ocr._crop(image, box, [[20, 0, 40, 24]])
        extended = fastimr_ocr._print_crop(image, box, crop)
        self.assertEqual(extended.height, 31)
        self.assertEqual(np.asarray(extended)[:, 20:].min(), 255)

    def test_clipped_scripts_use_only_strokes_connected_to_the_box(self):
        image = Image.new("L", (48, 48), 215)
        draw = ImageDraw.Draw(image)
        box = (4, 12, 44, 36)
        draw.rectangle((10, 9, 12, 16), fill=25)
        draw.rectangle((26, 32, 27, 38), fill=25)
        # Detached ink on adjacent lines and in other columns.
        draw.rectangle((10, 4, 12, 6), fill=0)
        draw.rectangle((34, 8, 39, 11), fill=0)
        draw.rectangle((6, 36, 11, 42), fill=0)
        crop = image.crop(box)
        result = fastimr_ocr._print_crop(image, box, crop)
        self.assertEqual(result.size, (40, 30))
        self.assertEqual(result.crop((0, 3, 40, 27)).tobytes(), crop.tobytes())
        self.assertEqual(result.getpixel((6, 0)), 25)
        self.assertEqual(result.getpixel((22, 29)), 25)
        self.assertEqual(result.getpixel((32, 1)), 215)
        self.assertEqual(result.getpixel((4, 29)), 215)

    def test_clipped_stroke_needs_a_clear_end_before_the_margin(self):
        image = Image.new("L", (24, 80), 255)
        ImageDraw.Draw(image).line((14, 0, 14, 79), fill=0, width=3)
        box = (0, 30, 24, 50)
        crop = image.crop(box)
        self.assertIs(fastimr_ocr._print_crop(image, box, crop), crop)
        self.assertIs(fastimr_ocr._print_crop(image, (0, 0, 24, 80), image), image)

    def test_overline_requires_an_isolated_rule_matching_the_full_width(self):
        box = (9, 15, 54, 43)
        for start, end, extra in [(7, 54, True), (7, 59, False), (20, 54, False)]:
            with self.subTest(start=start, end=end):
                image = Image.new("L", (65, 50), 225)
                draw = ImageDraw.Draw(image)
                draw.rectangle((start, 11, end, 12), fill=0)
                draw.rectangle((11, 16, 51, 36), fill=35)
                crop = image.crop(box)
                result = fastimr_ocr._print_crop(image, box, crop)
                self.assertEqual(result.height, 32 if extra else 28)
        reader = Mock(side_effect=[("A(x)", .999), (r"\overline{A(x)}", .99)])
        self.assertEqual(fastimr_ocr._read_print(reader, crop, image)[0], r"\overline{A(x)}")

    def test_print_retry_requires_a_confident_improvement(self):
        crop = Image.new("L", (30, 22), 255)
        more = Image.new("L", (30, 25), 255)
        initial = ("x_{a}", .95)
        for retry in (None, ("x_{q}", .952), ("x_{q}", .91)):
            reader = Mock(side_effect=[initial, retry])
            self.assertEqual(fastimr_ocr._read_print(reader, crop, more), initial)
        reader = Mock(side_effect=[None, ("x_{q}", .89)])
        self.assertIsNone(fastimr_ocr._read_print(reader, crop, more))
        reader = Mock(side_effect=[initial, ("x_{q}", .99)])
        self.assertEqual(fastimr_ocr._read_print(reader, crop, more), ("x_{q}", .99))

    def test_book_recovery_preserves_page_coordinates(self):
        image = Image.new("L", (52, 48), 255)
        ImageDraw.Draw(image).rectangle((14, 32, 18, 38), fill=0)
        book = Mock()
        book.recognize.side_effect = [None, ("x_{q}", .99)]
        reader = Mock()
        answer, = fastimr_ocr.recognize({"inline": reader}, image, [(4, 12, 44, 36)],
                                         time.monotonic()+10, book=book)
        self.assertEqual([call.args[0].height for call in book.recognize.call_args_list], [24, 27])
        self.assertEqual(answer["box"], [4, 12, 40, 24])
        self.assertEqual(answer["text"], "x_{q}")
        self.assertEqual(answer["mode"], "inline-book")
        reader.recognize_many.assert_not_called()

    def test_book_rechecks_merged_indices_at_source_resolution(self):
        image = Image.new("L", (80, 16), 255)
        ImageDraw.Draw(image).rectangle((1, 2, 78, 13), fill=0)
        box = (0, 0, 80, 16)
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder)
            image.resize((160, 32)).save(path / "detail-0.png")
            for high, accepted in [(("A_{1},A_{2}", .94), True),
                                   (("A_{1},A_{2}", .88), False), (("A_{1}", .99), False)]:
                book = Mock()
                book.recognize.side_effect = [None, high]
                generic = Mock()
                generic.recognize_many.return_value = [None]
                answer, = fastimr_ocr.recognize({"inline": generic}, image, [box],
                                                 time.monotonic()+10, detail=path, book=book)
                self.assertEqual(book.recognize.call_args.args[0].size, (160, 32))
                self.assertEqual(answer.get("mode") == "inline-book", accepted)
                self.assertEqual(answer["box"], list(box))
                self.assertEqual(generic.recognize_many.called, not accepted)

    def test_detail_confirms_book_scripts_without_losing_operators(self):
        high = Image.new("L", (140, 36), 0)
        verifier = Mock()
        for low, fine, confirmed, use_source in [
                (None, (r"C_{\nu}", .98), (r"C_{\nu}", .98), True),
                (None, (r"C_{\nu}", .98), (r"C_{\mu}", .99), False),
                (None, (r"\rho>0,", .91), ("p>0,", .89), True),
                (None, (r"\rho>0,", .91), ("k>0,", .99), False),
                (None, (r"\rho>0,", .91), ("p<0,", .99), False),
                (None, (r"\rho>0,", .91), ("p>1,", .99), False),
                (None, (r"\rho>0,", .91), None, False),
                (("E_{i}E_{j}", .99), ("E_{i}=E_{j}", .98), ("E_{i}=E_{j}", .99), True),
                (("E_{i}E_{j}", .99), ("E_{i}=E_{j}", .98), None, False),
                (("P_{k},P_{n}.", .98), (r"P_{k},P_{n},\ldots", .99),
                 (r"P_{k},P_{n},\ldots", .99), True),
                (("P_{k}+P_{n}", .91), ("P_{k}P_{n}", .99), ("P_{k}P_{n}", .99), False),
                (("P_{n}", .97), ("P_{n}", .94), None, False),
                (("P_{n}", .95), ("P_{n}", .98), None, True)]:
            verifier.printed.return_value = confirmed
            answer, source = fastimr_ocr._book_choice(low, fine, high, verifier)
            self.assertEqual(source, use_source)
            self.assertEqual(answer, fine if use_source else low)

    def test_two_independent_crops_can_confirm_a_weak_book_script(self):
        image = Image.new("L", (80, 16), 255)
        for x in (0, 25, 50):
            ImageDraw.Draw(image).rectangle((x+1, 2, x+18, 13), fill=0)
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder)
            image.crop((0, 0, 20, 16)).resize((40, 32)).save(path / "detail-0.png")
            for other, offset, ok in [(r"D_{\rho}.", 50, True), (r"D_{\phi}.", 50, False),
                                      (r"D^{\rho}.", 50, False), (r"D_{\rho}.", 25, False)]:
                book, generic = Mock(), Mock()
                book.recognize.side_effect = [None, (r"D_{\rho};", .91), (r"D_{\rho}", .99), (other, .99)]
                generic.recognize_many.return_value = [None]
                result = fastimr_ocr.recognize({"inline": generic}, image,
                    [(0, 0, 20, 16), (25, 0, 45, 16), (offset, 0, offset+20, 16)],
                    time.monotonic()+10, detail=path, book=book)
                self.assertEqual(result[0].get("text"), r"D_{\rho};" if ok else None)

    def test_detail_rechecks_a_weak_script_without_moving_or_changing_the_base(self):
        crop = Image.new("L", (22, 23), 0)
        high = Image.new("L", (44, 46), 0)
        for guess, valid in [(r"Q^{\nu},", True), ("Q_{n},", False), ("O^{n},", False),
                             (r"Q^{\nu}", False), ("Q^{n}+t", False)]:
            entry = {"mode": "expression", "confidence": .81, "text": r"Q^{\ast},"}
            verifier = Mock()
            verifier.printed.side_effect = lambda image, hint: (guess, .99) if image is high else None
            fastimr_ocr._verify_print(verifier, {}, entry, crop, crop, high)
            self.assertEqual(entry["text"], guess if valid else r"Q^{\ast},")
            self.assertEqual(entry["confidence"], .99 if valid else .81)
        entry = {"mode": "inline", "confidence": .76, "text": r"\lambda _{1}"}
        verifier.printed.side_effect = lambda image, hint: (r"\lambda_{1}", .99) if image is high and not hint else None
        fastimr_ocr._verify_print(verifier, {}, entry, crop, crop, high)
        self.assertEqual(entry["text"], r"\lambda_{1}")
        self.assertEqual(entry["confidence"], .99)
        entry = {"mode": "inline", "confidence": .72, "text": r"\lambda_{2}"}
        fastimr_ocr._verify_print(verifier, {}, entry, crop, crop, high)
        self.assertEqual(entry["text"], r"\lambda_{2}")

    def test_printed_source_retry_needs_structural_evidence(self):
        crop = Image.new("L", (80, 18), 255)
        high = Image.new("L", (160, 36), 255)
        for match, accepted in [(("P_{k},P_{n}", .97), True),
                                (("P_{k}", .99), False), (("P_{k},P_{n}", .92), False)]:
            reader = Mock(side_effect=[None, match])
            found = fastimr_ocr._read_print(reader, crop, crop, "", detail=high)
            self.assertEqual(found, match if accepted else None)

    def test_uncertain_script_yields_only_to_strong_source_fraction(self):
        image = Image.new("L", (100, 40), 0)
        weak = SimpleNamespace(latex="x_{i}", confidence=.52, math_score=.94, alternatives=())
        readers = {"inline": SimpleNamespace(recognize_many=lambda crops: [weak])}

        class Verifier:
            def printed(self, crop, original):
                return answer if crop.width == 200 and not original else None

        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder)
            image.resize((200, 80)).save(path / "detail-0.png")
            for answer, accept in [((r"\frac{x}{y}", .97), True), ((r"\frac{x}{y}", .93), False),
                                   (("T_{i}", .99), False)]:
                spatial = Mock()
                spatial.check.return_value = None
                def retry(path, boxes, entries, pending, *args):
                    for i in pending:
                        entries[i].update(text="x_{i}", mode="rapid-latex-ocr")

                with patch.object(fastimr_ocr, "fallback", side_effect=retry) as fallback:
                    result, = fastimr_ocr.recognize(readers, image, [(0, 0, *image.size)],
                                                     time.monotonic()+10, path/"page.png",
                                                     detail=path, spatial=spatial, verifier=Verifier())
                self.assertEqual(result.get("text"), answer[0] if accept else "x_{i}")
                self.assertEqual(spatial.check.called, not accept)
                self.assertEqual(fallback.called, not accept)

    def test_source_retry_keeps_coordinates_and_checks_geometry(self):
        image = Image.new("L", (60, 16), 0)
        boxes = [(x, 0, x+20, 16) for x in range(0, 60, 20)]
        strong = SimpleNamespace(latex="x^{2}", confidence=.96, alternatives=())
        reader = Mock()
        reader.recognize_many.side_effect = [[None, strong, None], [strong]]
        script = Mock()
        script.recognize_many.return_value = [None]
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder)
            for i, size in enumerate([(40, 32), (40, 32), (41, 32)]):
                Image.new("L", size, 0).save(path / f"detail-{i}.png")
            answers = fastimr_ocr.recognize({"expression": reader, "inline": script},
                                              image, boxes, time.monotonic()+10, detail=path)
        self.assertEqual(answers[0]["box"], [0, 0, 20, 16])
        self.assertEqual(answers[0]["verification"], "source")
        self.assertNotIn("verification", answers[1])
        self.assertIn("error", answers[2])

    def test_mark_recovery_on_abstention_only_in_inline_mode(self):
        class Verifier:
            def recover(self, crop, current):
                return ("G'", .98)
        image = Image.new("L", (20, 16), 0)
        reader = Mock()
        reader.recognize_many.return_value = [None]
        for modes in (["expression"], ["expression", "line"], ["expression", "inline"]):
            answer, = fastimr_ocr.recognize(dict.fromkeys(modes, reader), image, [(0, 0, 20, 16)],
                                             time.monotonic()+10, verifier=Verifier())
            self.assertEqual(answer.get("text"), "G'" if "inline" in modes else None)

    def test_printed_pass_sees_original_and_preserves_book_and_other_modes(self):
        class Verifier:
            def check(self, *args):
                return None

            def printed(self, crop, text, *, sequence=False):
                self.request = crop.size, text
                self.sequence = sequence
                return ("B_{1},", .96)

        verifier = Verifier()
        image = Image.new("L", (40, 16), 255)
        ImageDraw.Draw(image).rectangle((1, 2, 15, 10), fill=0)
        image.paste(image.crop((0, 0, 20, 16)), (20, 0))
        boxes = [(0, 0, 20, 16), (20, 0, 40, 16)]
        reading = SimpleNamespace(latex="B_{1}", confidence=.95, alternatives=())
        reader = Mock()
        reader.recognize_many.side_effect = lambda images: [reading for _ in images]
        for modes in (["expression"], ["expression", "line"]):
            answer, = fastimr_ocr.recognize(dict.fromkeys(modes, reader), image, boxes[:1],
                                             time.monotonic()+10, verifier=verifier)
            self.assertEqual(answer["text"], "B_{1}")
            self.assertFalse(hasattr(verifier, "request"))
        book = Mock()
        book.recognize.side_effect = [("A_{1}", .99), None]
        answers = fastimr_ocr.recognize({"expression": reader, "inline": reader}, image, boxes,
                                         time.monotonic()+10, verifier=verifier, book=book)
        self.assertEqual(verifier.request, ((20, 16), "B_{1}"))
        self.assertEqual([a["text"] for a in answers], ["A_{1}", "B_{1},"])
        self.assertEqual([a["verification"] for a in answers], ["book-glyphs", "print"])
        self.assertTrue(verifier.sequence)

    def test_only_confident_complete_layouts_can_skip_the_expensive_retry(self):
        class Verifier:
            def printed(self, crop, text, *, sequence=False):
                if text:
                    return None
                return ("a_{1}+b_{2}", .99 if crop.width == 60 else .90)

        image = Image.new("L", (100, 25), 0)
        boxes = [(0, 0, 60, 25), (60, 0, 100, 25)]
        reader = Mock()
        reader.recognize_many.side_effect = lambda images: [None for _ in images]
        with patch.dict(sys.modules, {"math_ocr": math_ocr}), patch.object(
                math_ocr, "recognize", return_value=[{"text": "B_{3}"}]) as rapid:
            answers = fastimr_ocr.recognize({"inline": reader}, image, boxes,
                                             time.monotonic()+10, "page.png", verifier=Verifier())
        self.assertEqual(rapid.call_args.args, ("page.png", boxes[1:]))
        self.assertEqual([a["text"] for a in answers], ["a_{1}+b_{2}", "B_{3}"])
        self.assertEqual(answers[0]["verification"], "print")
        self.assertEqual(answers[1]["mode"], "rapid-latex-ocr")
        self.assertFalse(fastimr_ocr._strong_layout("a_{1}", .999))
        self.assertTrue(fastimr_ocr._strong_layout("x=y", .99))
        self.assertFalse(fastimr_ocr._strong_layout("x=y", .92))
        self.assertFalse(fastimr_ocr._strong_layout("x=", .99))

    def test_whole_print_reading_requires_math_and_competes_with_trusted_script(self):
        class Verifier:
            def printed(self, crop, text, *, gated=False, original_confidence=1.):
                self.request = text, gated, original_confidence
                return self.result

        verifier = Verifier()
        verifier.result = ("A_{1}", .96)
        params = {"gated", "original_confidence"}
        crop = Image.new("L", (21, 21), 0)
        reading = SimpleNamespace(latex="A_{l}", math_score=.89, confidence=.76)

        def verify():
            return fastimr_ocr._gated_print(verifier, reading, crop, crop, crop, params)

        self.assertIsNone(verify())
        self.assertFalse(hasattr(verifier, "request"))
        reading.math_score = .97
        self.assertEqual(verify(), verifier.result)
        self.assertEqual(verifier.request, ("A_{l}", True, .76))
        reading.confidence = .28
        verifier.result = ("A_{1}", .85)
        self.assertIsNone(verify())
        self.assertEqual(verifier.request, ("", True, 1.))
        verifier.result = (r"y=\arccos x", .88)
        self.assertEqual(verify(), verifier.result)
        self.assertTrue(fastimr_ocr._strong_layout(r"\|x\|^{2}", .98))
        self.assertFalse(fastimr_ocr._strong_layout(r"\|x", .98))

    def test_later_inline_batches_finish_before_one_page_retry(self):
        image = Image.new("L", (680, 20), 0)
        boxes = [(x, 0, x+20, 20) for x in range(0, 680, 20)]
        reading = SimpleNamespace(latex="x_{2}", confidence=.96, math_score=.98, alternatives=())
        reader = Mock()
        reader.recognize_many.side_effect = [[None] + [reading]*31, [reading, None]]

        def retry(path, selected, **options):
            self.assertEqual(reader.recognize_many.call_count, 2)
            self.assertEqual(selected, [boxes[0], boxes[-1]])
            return [{"text": "a+b"}, {"error": "Formula time budget exhausted"}]

        with patch.dict(sys.modules, {"math_ocr": math_ocr}), patch.object(
                math_ocr, "recognize", side_effect=retry) as rapid:
            answers = fastimr_ocr.recognize({"inline": reader}, image, boxes,
                                             time.monotonic()+10, "page.png")
        rapid.assert_called_once()
        self.assertEqual(answers[0]["text"], "a+b")
        self.assertEqual([a["text"] for a in answers[1:-1]], ["x_{2}"]*32)
        self.assertEqual(answers[-1]["error"], "Formula time budget exhausted")

    def test_expression_before_script_and_no_double_vote_in_spelling(self):
        create = lambda mode: mode
        self.assertEqual(fastimr_ocr.readers_for(create, True),
                         {"expression": "expression", "inline": "script"})
        self.assertEqual(fastimr_ocr.readers_for(create, True, spelling=True),
                         {"expression": "expression"})

        def previous(mode):
            if mode in ("expression", "script"):
                raise ValueError("unsupported mode")
            return mode
        self.assertEqual(fastimr_ocr.readers_for(previous, True),
                         {"scientific": "scientific", "inline": "inline"})
        self.assertEqual(list(fastimr_ocr.readers_for(previous, False)),
                         ["multiline", "display", "scientific", "line"])

    def test_full_formulas_preserve_extended_notation_and_line_fallback(self):
        image = Image.new("L", (120, 20), 0)
        boxes = [(x, 0, x+30, 20) for x in range(0, 120, 30)]
        answers = {"multiline": [None]*4, "display": [None]*4,
                   "expression": [r"F=\mathbb{L}Y", r"A\longrightarrow B", "x+y", "3<5"],
                   "scientific": [None, None], "line": [None, "3<5"]}

        def reader(mode):
            def read(crops):
                self.assertEqual(len(list(crops)), len(answers[mode]))
                return [SimpleNamespace(latex=text, confidence=.99) if text else None
                        for text in answers[mode]]
            return SimpleNamespace(recognize_many=read)

        readers = fastimr_ocr.readers_for(reader, False)
        results = fastimr_ocr.recognize(readers, image, boxes, time.monotonic()+10)
        self.assertEqual([r["text"] for r in results], answers["expression"])
        self.assertEqual([r["mode"] for r in results], ["expression"]*3+["line"])

    def test_weak_or_flattened_inline_predictions_retry_locally(self):
        image = Image.new("L", (140, 20), 0)
        boxes = [(0, 0, 20, 20), (20, 0, 100, 20), (100, 0, 140, 20)]
        answers = [SimpleNamespace(latex=text, confidence=score, math_score=.99)
                   for text,score in [("x^{2}",.85), ("S-S",.96), ("a_{i}",.45)]]
        readers = {"inline": SimpleNamespace(recognize_many=lambda crops: answers)}
        with patch.dict(sys.modules, {"math_ocr": math_ocr}), patch.object(
            math_ocr, "recognize", return_value=[{"text":r"S\longrightarrow S"}, {"error":"uncertain"}]
        ) as rapid:
            results = fastimr_ocr.recognize(readers, image, boxes, time.monotonic()+10, "page.png")
        self.assertEqual(rapid.call_args.args, ("page.png", boxes[1:]))
        self.assertEqual(results[0]["text"], "x^{2}")
        self.assertEqual(results[1]["text"], r"S\longrightarrow S")
        self.assertEqual(results[1]["mode"], "rapid-latex-ocr")
        self.assertNotIn("text", results[2])

    def test_complete_compact_notation_can_use_wider_crops(self):
        image = Image.new("L", (90, 24), 0)

        def accepted(text, confidence=.89, math=.99, crop=image):
            reading = SimpleNamespace(latex=text, confidence=confidence, math_score=math)
            return fastimr_ocr.compact_notation(reading, crop)

        for text in ("H(t)", "g^{q}(X)", "SU(2)", "F(x_{n},y)", "P,Q,R", "x_{a},z_{i}"):
            self.assertTrue(accepted(text), text)
        for text in ("word", "S-S", "a+", "H(t", "f(x,)", "(x)", "x,y,", "a,b,c,d", "GL"):
            self.assertFalse(accepted(text), text)
        self.assertFalse(accepted("H(t)", confidence=.75))
        self.assertFalse(accepted("H(t)", math=.94))
        self.assertFalse(accepted("H(t)", crop=Image.new("L", (135, 24), 0)))

        # A tall isolated first glyph contradicts an x-height reading.
        separated = image.copy()
        separated.paste(255, (16, 0, 20, 24))
        self.assertFalse(accepted("o(t)", crop=separated))
        separated.paste(255, (0, 0, 16, 10))
        self.assertTrue(accepted("o(t)", crop=separated))

    def test_inline_local_retry_keeps_confirmed_math_alphabet(self):
        image = Image.new("L", (240, 24), 0)
        boxes = [(x, 0, x+60, 24) for x in range(0, 240, 60)]
        answers = [SimpleNamespace(latex=text, confidence=.89, math_score=.99)
                   for text in ("F(x)", "so(3)", "H(t)", "g_{i}(z)")]
        readers = {"inline": SimpleNamespace(recognize_many=lambda crops: answers)}
        fallback = [{"text": r"\mathbb{F}(x)"}, {"text": r"{\mathfrak{s o}}(3)"},
                    {"text": r"\mathcal{N}(t)"}, {"error": "uncertain"}]
        with patch.dict(sys.modules, {"math_ocr": math_ocr}), patch.object(
            math_ocr, "recognize", return_value=fallback
        ):
            results = fastimr_ocr.recognize(readers, image, boxes, time.monotonic()+10, "page.png")
        self.assertEqual([r["text"] for r in results],
                         [r"\mathbb{F}(x)", r"{\mathfrak{s o}}(3)", "H(t)", "g_{i}(z)"])
        self.assertEqual([r["mode"] for r in results], ["rapid-latex-ocr"]*2+["inline"]*2)
        self.assertNotIn("error", results[-1])
        self.assertNotIn("confidence", results[0])
        self.assertEqual(results[-1]["confidence"], .89)
        direct = fastimr_ocr.recognize(readers, image, boxes, time.monotonic()+10)
        self.assertEqual([r["text"] for r in direct], [x.latex for x in answers])

    def test_book_pairs_only_resolve_an_actual_uncertain_candidate(self):
        def answer(text, score):
            return SimpleNamespace(latex=text, confidence=score)
        weak = SimpleNamespace(latex="H_{l}", confidence=.60, math_score=.99,
                               alternatives=(answer("H_{1}", .56),))
        self.assertIsNone(fastimr_ocr.book_choice(weak, "H^1"))
        self.assertIsNone(fastimr_ocr.book_choice(weak, "H_7"))
        self.assertIsNone(fastimr_ocr.book_choice(weak, "?_1"))
        self.assertEqual(fastimr_ocr.book_choice(weak, {"mark": "_1"}).latex, "H_{1}")
        for hint in ("^1", "_7", "_L", None):
            self.assertIsNone(fastimr_ocr.book_choice(weak, {"mark": hint}))
        numeric = SimpleNamespace(latex="H_{2}", confidence=.60, math_score=.99,
                                  alternatives=weak.alternatives)
        self.assertIsNone(fastimr_ocr.book_choice(numeric, {"mark": "_1"}))
        image = Image.new("L", (330, 10), 0)
        boxes = [(x, 0, x+10, 10) for x in range(0, 330, 10)]
        reader = SimpleNamespace(recognize_many=lambda crops: [weak for _ in crops])
        results = fastimr_ocr.recognize({"inline": reader}, image, boxes, time.monotonic()+10,
                                        book_pairs={"32": "H_1"})
        self.assertTrue(all("error" in r for r in results[:-1]))
        self.assertEqual(results[-1]["text"], "H_{1}")
        self.assertEqual(results[-1]["mode"], "inline-book")
        self.assertEqual(results[-1]["confidence"], .56)
        weak.confidence = .95
        self.assertIsNone(fastimr_ocr.book_choice(weak, "H_1"))
        weak.confidence, weak.math_score = .60, .95
        self.assertIsNone(fastimr_ocr.book_choice(weak, "H_1"))

    def test_spatial_retry_is_lazy_bounded_and_requires_agreement(self):
        image = Image.new("L", (24, 20), 0)
        proposal = SimpleNamespace(latex="Z_{p}", math_score=.99, confidence=.62, alternatives=())
        factory = Mock()
        reader = factory.return_value
        reader.recognize.side_effect = [
            SimpleNamespace(latex="Z_{q}", confidence=.99),
            SimpleNamespace(latex="Z_{p}", confidence=.52),
            SimpleNamespace(latex=r"\mathbb{Z}_{p}", confidence=.97)]
        retry = fastimr_ocr.SpatialRetry(factory)
        deadline = time.monotonic()+30
        self.assertIsNone(retry.check(proposal, image, time.monotonic()+1))
        for text in ("word", "S-S", "x(", "X^{"):
            rejected = SimpleNamespace(latex=text, math_score=.99, confidence=.60, alternatives=())
            self.assertIsNone(retry.check(rejected, image, deadline))
        self.assertIsNone(retry.check(proposal, image, deadline, "Z _{p}"))
        factory.assert_not_called()
        self.assertIsNone(retry.check(proposal, image, deadline))
        self.assertIsNone(retry.check(proposal, image, deadline))
        self.assertEqual(retry.check(proposal, image, deadline).latex, r"\mathbb{Z}_{p}")
        self.assertIsNone(retry.check(proposal, image, deadline))
        factory.assert_called_once_with(mode="spatial", single_pass=True)
        self.assertEqual(reader.recognize.call_count, 3)

    def test_missing_spatial_weights_still_allow_local_fallback(self):
        image = Image.new("L", (40, 20), 0)
        proposal = SimpleNamespace(latex="Z_{p}", math_score=.99, confidence=.60, alternatives=())
        readers = {"inline": SimpleNamespace(recognize_many=lambda crops: [proposal, proposal])}
        factory = Mock(side_effect=FileNotFoundError("missing decoder"))
        boxes = [(0, 0, 20, 20), (20, 0, 40, 20)]
        with patch.dict(sys.modules, {"math_ocr": math_ocr}), patch.object(
            math_ocr, "recognize", return_value=[{"text": "Z_{p}"}, {"text": "Y_{p}"}]
        ):
            results = fastimr_ocr.recognize(readers, image, boxes, time.monotonic()+30, "page.png",
                                            spatial=fastimr_ocr.SpatialRetry(factory))
        self.assertEqual([r["mode"] for r in results], ["rapid-latex-ocr"]*2)
        factory.assert_called_once()

    def test_glyph_verification_precedes_retry_and_skips_spelling(self):
        image = Image.new("L", (32, 24), 0)
        proposal = SimpleNamespace(latex=r"\Theta _{1}", confidence=.98, math_score=.99,
                                   alternatives=[SimpleNamespace(latex="S_{1}", confidence=.76)])
        reader = SimpleNamespace(recognize_many=lambda crops: [proposal])
        verifier = Mock()
        verifier.check.return_value = (r"\mathfrak{S}_{1}", .96)
        for mode, text in [("inline", r"\mathfrak{S}_{1}"), ("expression", proposal.latex)]:
            answer, = fastimr_ocr.recognize({mode: reader}, image, [(0, 0, 32, 24)], time.monotonic()+30,
                                             verifier=verifier)
            self.assertEqual(answer["text"], text)
        self.assertEqual(verifier.check.call_count, 1)
        self.assertEqual(verifier.check.call_args.args[-1], ["S_{1}"])

    def test_only_retry_uncertain_or_unread_ink(self):
        image = Image.new("L", (80, 20), 0)
        image.paste(255, (20, 0, 40, 20))
        boxes = [(x, 0, x+20, 20) for x in range(0, 80, 20)]
        answers = [SimpleNamespace(latex="A=B", confidence=.99),
                   SimpleNamespace(latex="C=D", confidence=.71), None]
        readers = {"scientific": SimpleNamespace(recognize_many=lambda crops: answers)}
        with patch.dict(sys.modules, {"math_ocr": math_ocr}), patch.object(
            math_ocr, "recognize", return_value=[{"text": "C=0"}, {"error": "timeout"}]
        ) as rapid:
            results = fastimr_ocr.recognize(readers, image, boxes, time.monotonic()+10, "page.png")
        self.assertEqual(rapid.call_args.args, ("page.png", boxes[2:]))
        self.assertEqual(results[0]["mode"], "scientific")
        self.assertIn("error", results[1])
        self.assertEqual(results[2]["mode"], "rapid-latex-ocr")
        self.assertEqual(results[2]["text"], "C=0")
        self.assertNotIn("confidence", results[2])
        self.assertEqual(results[3]["error"], "timeout")

    def test_deadline_and_disabled_fallback(self):
        image = Image.new("L", (10, 10), 0)
        with patch.dict(sys.modules, {"math_ocr": math_ocr}), patch.object(math_ocr, "recognize") as rapid:
            for path, deadline in [(None, time.monotonic()+10), ("page.png", 0)]:
                results = fastimr_ocr.recognize({}, image, [(0, 0, 10, 10)], deadline, path)
                self.assertIn("error", results[0])
            rapid.assert_not_called()


class MathInputTests(unittest.TestCase):
    def test_clipped_neighbor_does_not_change_inline_formula_scale(self):
        image = Image.new("L", (210, 40), 255)
        draw = ImageDraw.Draw(image)
        draw.line((90, 0, 94, 0), fill=0)
        draw.rectangle((0, 8, 209, 39), fill=0)
        self.assertEqual(math_ocr.trim_line_edges(image, 26).size, (210, 32))
        draw.line((90, 1, 94, 1), fill=0)
        self.assertIs(math_ocr.trim_line_edges(image, 26), image)
        draw.line((90, 1, 94, 1), fill=255)
        draw.line((90, 0, 135, 0), fill=0)
        self.assertIs(math_ocr.trim_line_edges(image, 26), image)

    def test_index_retry_requires_agreement_and_preserves_printed_period(self):
        image = Image.new("L", (270, 60), 255)
        draw = ImageDraw.Draw(image)
        for x in (4, 50, 93, 147, 195, 220):
            draw.rectangle((x, 5, x+8, 55), fill=0)
        source = r"(X_{\i}^{3},Y_{i}^{1})\ ."
        retry = r"(X_{i}^{3},Y_{i}^{1})\,."
        def read(second):
            calls = iter([(source, 0), (second, 0)])
            return math_ocr.read_single_formula(lambda _: next(calls), image)
        self.assertEqual(read(retry), r"(X_{i}^{3},Y_{i}^{1})")
        self.assertEqual(read(retry.replace("3", "2")), r"(X_{\i}^{3},Y_{i}^{1})")
        draw.rectangle((235, 47, 241, 53), fill=0)
        self.assertEqual(math_ocr.check_terminal_mark(retry, image), retry)

    def test_wrapped_arrow_sequence_keeps_both_rows_and_edge_dots(self):
        image = Image.new("L", (360, 60), 255)
        draw = ImageDraw.Draw(image)
        for offset, top in [(32, 2), (63, 34)]:
            for x in (offset, offset+103):
                draw.line((x, top+9, x+25, top+9), fill=0, width=2)
                draw.polygon([(x+20, top+6), (x+26, top+9), (x+20, top+12)], fill=0)
            for x in (offset+46, offset+62):
                draw.rectangle((x, top, x+6, top+19), fill=0)
        draw.rectangle((16, 34, 24, 53), fill=0)
        for x in (3, 11, 19):
            draw.rectangle((x, 10, x+2, 12), fill=0)
            draw.rectangle((x+200, 42, x+202, 44), fill=0)
        draw.rectangle((228, 50, 230, 52), fill=0)
        first = r"\longrightarrow A\longrightarrow"
        second = r"B\longrightarrow C\longrightarrow"
        with patch.object(math_ocr, "formula_context", return_value=None), patch.object(
            math_ocr, "decode_view", side_effect=[(first, None), (second+second, None), (second, None)]
        ):
            result = math_ocr.read_split_sequence(None, image)
        self.assertEqual(result, r"\begin{gathered}\cdots " + first + r"\\" + second + r"\cdots.\end{gathered}")
        with patch.object(math_ocr, "formula_context", return_value=None), patch.object(
            math_ocr, "decode_view", return_value=(first, None)
        ):
            self.assertIsNone(math_ocr.read_split_sequence(None, image))
        # A plain pair of rows without the continuation dots is not a sequence.
        draw.rectangle((0, 0, 22, 18), fill=255)
        self.assertIsNone(math_ocr.read_split_sequence(None, image))

    def test_distant_specks_do_not_widen_formula(self):
        image = Image.new("L", (120, 50), 255)
        draw = ImageDraw.Draw(image)
        draw.rectangle((40, 15, 49, 34), fill=0)
        draw.rectangle((70, 15, 79, 34), fill=0)
        draw.rectangle((3, 20, 5, 21), fill=0)
        draw.point((115, 25), fill=0)
        cleaned, _ = math_ocr.clean_crop(image)
        self.assertEqual(cleaned.size, (40, 20))

    def test_decimal_point_and_prime_are_retained(self):
        image = Image.new("L", (120, 60), 255)
        draw = ImageDraw.Draw(image)
        draw.rectangle((40, 20, 49, 39), fill=0)
        draw.rectangle((70, 20, 79, 39), fill=0)
        draw.rectangle((58, 37, 59, 38), fill=0)
        draw.rectangle((82, 14, 83, 16), fill=0)
        cleaned, _ = math_ocr.clean_crop(image)
        self.assertEqual(cleaned.size, (44, 26))
        self.assertEqual(cleaned.getpixel((18, 23)), 0)
        self.assertEqual(cleaned.getpixel((42, 0)), 0)

    def test_prose_page_is_not_squeezed_into_one_formula(self):
        image = Image.new("L", (400, 1000), 255)
        draw = ImageDraw.Draw(image)
        for y in range(10, 990, 25):
            for x in range(10, 390, 15):
                draw.rectangle((x, y, x+7, y+12), fill=0)
        with self.assertRaisesRegex(ValueError, "Turn off Math only"):
            math_ocr.prepare_crop(image)

    def test_empty_crop_is_rejected(self):
        with self.assertRaisesRegex(ValueError, "No mathematical ink"):
            math_ocr.prepare_crop(Image.new("L", (100, 50), 255))

    def test_isolated_speck_is_not_an_equation(self):
        image = Image.new("L", (100, 80), 255)
        image.putpixel((10, 10), 0)
        self.assertEqual(list(math_ocr.equation_boxes(image)), [])

    def test_formula_syntax_is_checked(self):
        for text in [r"\frac{1}{3}", r"\begin{array}{cc}a&b\\c&d\end{array}", r"\{x\}"]:
            math_ocr.validate_latex(text)
        for text in [r"\frac{1}{", r"\begin{array}x\end{matrix}", "}x{", "{}" * 21]:
            with self.subTest(text=text), self.assertRaises(ValueError):
                math_ocr.validate_latex(text)

    def test_decoder_adapter_changes_token_and_requires_matching_weights(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory)
            weights = {"decoder": path / "weights"}
            weights["decoder"].write_bytes(b"base decoder")
            delta = np.zeros((5, 5))
            delta[1, 4] = 1
            np.savez(path / "adapter.npz", version=1, weights=math_ocr.weight_signature(weights), delta=delta)
            adapter = math_ocr.DecoderAdapter(path / "adapter.npz", weights)
            weights["decoder"].write_bytes(b"different decoder")
            with self.assertRaisesRegex(ValueError, "does not match"):
                math_ocr.DecoderAdapter(path / "adapter.npz", weights)

        logits = [np.array([0, 0, 0, 2, 1.5]), np.array([0, 0, 1, 0, 0])]
        decoder = SimpleNamespace(bos_token=1, eos_token=2, max_seq_len=5,
                                  decoder=SimpleNamespace(session=lambda _: [logits.pop(0)[None, None]]))
        tokenizer = SimpleNamespace(tokenizer=SimpleNamespace(get_vocab_size=lambda: 5),
                                    token2str=lambda tokens: [str(tokens.item())])
        reader = SimpleNamespace(encoder_decoder=decoder, tokenizer=tokenizer, post_process=str)
        self.assertEqual(adapter.decode(reader, None), "4")

    def test_retry_preserves_first_reading_when_second_view_times_out(self):
        policy = math_ocr.FormulaRetryPolicy.__new__(math_ocr.FormulaRetryPolicy)
        policy.gate, policy.margin = 0.20, 0.08
        trace = {}
        reads = [{"text": "x=1", "loss": 0.5}, {"error": "Timed out", "loss": None}]
        with patch.object(math_ocr, "read_formula_view", side_effect=reads) as view:
            with patch.object(math_ocr.time, "monotonic", side_effect=[0.0, 1.0]):
                self.assertEqual(policy.read(None, None, 3.0, trace), "x=1")
        self.assertEqual(view.call_args_list[1].args[-1], 2.0)
        self.assertTrue(trace["attempted"])
        self.assertFalse(trace["selected"])

    def test_one_bad_crop_does_not_discard_other_equations(self):
        image = Image.new("L", (100, 60), 255)
        ImageDraw.Draw(image).rectangle((10, 10, 19, 29), fill=0)
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / "scan.png"
            image.save(path)
            with patch.object(math_ocr, "LaTeXOCR") as constructor:
                constructor.return_value.return_value = (r"x=1", 0)
                result = math_ocr.recognize(path, [(0, 0, 30, 40), (50, 0, 80, 40), (0, 0, 30, 40)])
        self.assertEqual([entry.get("text") for entry in result], ["x=1", None, "x=1"])
        self.assertIn("No mathematical ink", result[1]["error"])
        self.assertEqual(constructor.return_value.call_count, 2)

    def test_time_budget_preserves_completed_readings(self):
        image = Image.new('L', (30, 40), 255)
        ImageDraw.Draw(image).rectangle((5, 5, 15, 25), fill=0)
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'scan.png'; image.save(path)
            with patch.object(math_ocr, 'create_model') as constructor, patch.object(math_ocr.time, 'monotonic', side_effect=[0,0,2,2]):
                constructor.return_value.return_value = ('x=1', 0)
                progress = []
                result = math_ocr.recognize(path, [(0,0,30,40)]*3, time_budget=1, progress=lambda n,total: progress.append((n,total)))
        self.assertEqual(result[0]['text'], 'x=1')
        self.assertEqual([r.get('error') for r in result[1:]], ['Formula time budget exhausted']*2)
        self.assertEqual(progress, [(1,3),(2,3),(3,3)])
        constructor.return_value.assert_called_once()

    @unittest.skipUnless(hasattr(signal, 'setitimer'), 'Requires Unix crop deadlines')
    def test_wrapped_alarm_preserves_short_timeout_message(self):
        with self.assertRaisesRegex(TimeoutError, "^Formula crop exceeded its time limit$"):
            with math_ocr.crop_deadline(10):
                try:
                    signal.raise_signal(signal.SIGALRM)
                except TimeoutError as error:
                    raise ValueError("decoder traceback") from error
        with self.assertRaisesRegex(ValueError, "decoder failure"):
            with math_ocr.crop_deadline(10):
                raise ValueError("decoder failure")

    @unittest.skipUnless(hasattr(signal, 'setitimer'), 'Requires Unix crop deadlines')
    def test_slow_crop_does_not_block_other_formulas(self):
        image = Image.new('L', (30, 40), 255)
        ImageDraw.Draw(image).rectangle((5, 5, 15, 25), fill=0)
        calls = 0
        def model(_):
            nonlocal calls
            calls += 1
            if calls == 1: time.sleep(.2)
            return 'x=1', 0
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'scan.png'; image.save(path)
            with patch.object(math_ocr, 'create_model', return_value=model):
                result = math_ocr.recognize(path, [(0,0,30,40)]*2, crop_timeout=.02)
        self.assertIn('time limit', result[0]['error'])
        self.assertEqual(result[1]['text'], 'x=1')


if __name__ == "__main__":
    unittest.main()
