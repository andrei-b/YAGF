import json
import random
import string
from pathlib import Path
import sys
import tempfile
import unittest

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "tools"))
try:
    import numpy as np
    from PIL import Image, ImageDraw
    import inline_math as reader
except ImportError as exc:
    raise unittest.SkipTest(str(exc)) from exc

try:
    import torch
    import onnx
    import onnxruntime
    import train_inline_math as training
    import benchmark_inline_math as benchmark
except ImportError:
    training = None


class DecoderTests(unittest.TestCase):
    def test_ctc_merge_and_distinct_script_positions(self):
        rows = [("H", 0), ("H", 0), ("2", 1), ("", 0), ("2", 1), ("2", 2),
                ("(", 0), ("E", 0), ("γ", 1), (")", 0)]
        glyphs = np.full((len(rows), len(reader.GLYPHS)+1), -20.)
        roles = np.full((len(rows), 3), -20.)
        for t, (char, role) in enumerate(rows):
            glyphs[t, reader.GLYPHS.index(char)+1 if char else 0] = 0
            roles[t, role] = 0
        glyphs[8, reader.GLYPHS.index("y")+1] = -1
        results = reader.decode(glyphs, roles)
        self.assertEqual([r["text"] for r in results], [r"H_{22}^{2}(E_{\gamma})", "H_{22}^{2}(E_{y})"])
        self.assertGreater(results[0]["confidence"], results[1]["confidence"])

    def test_alternate_base_preserves_script_and_role(self):
        glyphs = np.full((2, len(reader.GLYPHS)+1), -20.)
        roles = np.full((2, 3), -20.)
        roles[0, 0] = 0
        glyphs[0, reader.GLYPHS.index("K")+1] = 0
        glyphs[0, reader.GLYPHS.index("Λ")+1] = -.4
        glyphs[1, reader.GLYPHS.index("n")+1] = 0
        for role, marker in ((1, "_"), (2, "^")):
            roles[1] = -20
            roles[1, role] = 0
            top, alternate = reader.decode(glyphs, roles)
            self.assertEqual(top["text"], "K"+marker+"{n}")
            self.assertEqual(alternate["text"], r"\Lambda "+marker+"{n}")
            self.assertEqual(alternate["alternate"], "base")
            self.assertLess(alternate["confidence"], top["confidence"])
        glyphs[0, reader.GLYPHS.index("Λ")+1] = -4
        self.assertEqual(len(reader.decode(glyphs, roles)), 1)

    def test_components_keep_dots_and_overlapping_boxes(self):
        image = np.zeros((1, 32, 128), np.float32)
        image[0, 3:26, 3:6] = 1
        image[0, 3:6, 6:20] = 1
        image[0, 13:15, 17:20] = 1
        image[0, 18:30, 16:19] = 1
        image[0, 9, 33] = 1
        original = image.copy()
        parts = reader.separate_glyphs(image)
        self.assertEqual([box for box, _ in parts], [(3, 3, 17, 23), (16, 13, 4, 17)])
        self.assertEqual(parts[0][1].shape, (24, 24))
        self.assertEqual(parts[0][1][14:, 13:].max(), 0.)
        np.testing.assert_array_equal(image, original)
        self.assertFalse(reader.separate_glyphs(np.zeros_like(image)))

    def test_shape_support_preserves_vertical_role_and_book_choice(self):
        glyphs = np.full((2, len(reader.GLYPHS)+1), -20.)
        roles = np.full((2, 3), -20.)
        roles[0, 0] = roles[1, 2] = 0
        glyphs[0, reader.GLYPHS.index("x")+1] = 0
        glyphs[1, reader.GLYPHS.index("d")+1] = 0
        glyphs[1, reader.GLYPHS.index("k")+1] = -.12
        shape = np.zeros((2, len(reader.GLYPHS)))
        shape[0, reader.GLYPHS.index("x")] = 1
        shape[1, reader.GLYPHS.index("k")] = .98
        parts = [((3, 10, 15, 18), shape[0]), ((21, 2, 9, 12), shape[1])]
        self.assertEqual(reader.decode(glyphs, roles, parts)[0]["text"], "x^{k}")
        # Height conflicts must not turn a power into a subscript.
        parts[1] = ((21, 21, 9, 11), shape[1])
        self.assertEqual(reader.decode(glyphs, roles, parts)[0]["text"], "x^{d}")
        roles[1] = [-20., 0., -20.]
        self.assertEqual([r["text"] for r in reader.decode(glyphs, roles, parts)], ["x_{k}", "x_{d}"])

    def test_pair_uses_relative_size_and_keeps_book_alternate(self):
        glyphs = np.full((2, len(reader.GLYPHS)+1), -20.)
        roles = np.full((2, 3), -20.)
        roles[0, 0] = roles[1, 1] = 0
        shapes = np.zeros((2, len(reader.GLYPHS)))
        for i, char in enumerate("Vc"):
            shapes[i, reader.GLYPHS.index(char)] = 1.
            glyphs[i, reader.GLYPHS.index(char)+1] = 0
        for height, expected in ((13, ["V_{C}", "V_{c}"]), (8, ["V_{c}"])):
            parts = [((2, 2, 19, 20), shapes[0]), ((21, 15, 10, height), shapes[1])]
            pairs = {role: (candidate, shapes) for role, candidate in reader.script_candidates(parts)}
            readings = reader.decode(glyphs, roles, parts, pair=pairs)
            self.assertEqual([r["text"] for r in readings], expected)
        self.assertIsNone(reader.script_case("V", "c", .51))
        self.assertEqual(reader.script_case("r", "O", .65), "o")

    def test_missing_dot_requires_an_ambiguous_short_subscript(self):
        labels = [reader.token("K"), reader.token("1", "sub")]
        scores = np.zeros((2, len(reader.GLYPHS)))
        scores[0, reader.GLYPHS.index("K")] = .98
        scores[1, reader.GLYPHS.index("i")] = .4
        layout = [1., .32, .48, .43]
        pairs = {1: ((0, 1, layout), scores)}
        self.assertTrue(reader.missing_dot(labels, pairs, .9))
        self.assertFalse(reader.missing_dot(labels, pairs, .4))
        self.assertFalse(reader.missing_dot([labels[0], reader.token("1", "sup")], pairs, .99))
        self.assertFalse(reader.missing_dot([*labels, labels[1]], pairs, .99))
        layout[2] = .72
        self.assertFalse(reader.missing_dot(labels, pairs, .99))
        layout[2] = .48
        scores[1, reader.GLYPHS.index("1")] = .60
        self.assertFalse(reader.missing_dot(labels, pairs, .99))

    def test_retry_cannot_invent_a_missing_dot(self):
        class FakeReader:
            glyphs = True
            pairs = False
            read = reader.Reader.read

            def _pass(self, pixels):
                old = {"text": "B_{1}", "confidence": .68}
                revised = {"text": "B_{i}", "confidence": .99, "stem": True}
                return [{"math": .99, "readings": [old] if len(pixels) == 1 else [revised, old]}
                        for _ in pixels]

        result = FakeReader().read([np.zeros((1, 32, 128), np.float32)])
        self.assertEqual(result[0]["readings"][0]["text"], "B_{1}")

    def test_small_glyph_vote_needs_a_matching_candidate_and_printed_position(self):
        class Glyphs:
            def run(self, outputs, inputs):
                scores = np.zeros((2, len(reader.DETAIL_LABELS)))
                for row, label in zip(scores, "Hi"):
                    row[reader.DETAIL_LABELS.index(label)] = .99
                return (scores,)

        image = np.zeros((1, 32, 128), np.float32)
        image[0, 4:24, 4:17] = 1
        image[0, 17:29, 19:23] = 1

        def verify(first, alternative, math=.99):
            output = {"math": math, "readings": [{"text": first, "confidence": .89},
                                                  {"text": alternative, "confidence": .55}]}
            reader.visual_choice(Glyphs(), image, output)
            return output["readings"][0]["text"]

        self.assertEqual(verify("H_{t}", "H_{i}"), "H_{i}")
        self.assertEqual(verify("H_{t}", "H_{1}"), "H_{t}")
        self.assertEqual(verify("H^{t}", "H^{i}"), "H^{t}")
        self.assertEqual(verify("H_{t}", "H_{i}", .5), "H_{t}")
        self.assertEqual(verify("K_{t}", "K_{i}"), "K_{t}")

    def test_pair_never_changes_script_position_or_multiple_indices(self):
        parts = [((2, 9, 15, 20), None), ((18, 1, 8, 12), None)]
        votes = np.zeros((2, len(reader.GLYPHS)))
        votes[0, reader.GLYPHS.index("x")] = votes[1, reader.GLYPHS.index("k")] = 1.
        pairs = {role: (candidate, votes) for role, candidate in reader.script_candidates(parts)}
        self.assertEqual(set(pairs), {2})
        for tokens in ([reader.token("x"), reader.token("d", "sub")],
                       [reader.token("x"), reader.token("d")],
                       [reader.token("x"), reader.token("d", "sup"), reader.token("2", "sup")]):
            self.assertEqual(reader.check_pair(tokens, parts, pairs)[0], tokens)
        self.assertFalse(list(reader.script_candidates(parts + [((24, 1, 7, 11), None)])))
        self.assertFalse(list(reader.script_candidates([parts[0], ((40, 1, 7, 11), None)])))

    def test_pair_preserves_strong_contradictory_shape_evidence(self):
        parts = [((2, 8, 16, 20), None), ((19, 0, 8, 12), None)]
        tokens = [reader.token("n"), reader.token("2", "sup")]
        votes = np.zeros((2, len(reader.GLYPHS)))
        votes[0, reader.GLYPHS.index("m")] = votes[1, reader.GLYPHS.index("2")] = 1.
        pairs = {role: (candidate, votes) for role, candidate in reader.script_candidates(parts)}
        detail = np.zeros(len(reader.GLYPHS))
        detail[reader.GLYPHS.index("n")] = .98
        parts = [(parts[0][0], detail), (parts[1][0], votes[1])]
        self.assertEqual(reader.check_pair(tokens, parts, pairs)[0], tokens)
        detail[reader.GLYPHS.index("n")] = .50
        self.assertEqual(reader.latex(reader.check_pair(tokens, parts, pairs)[0]), "m^{2}")

    def test_switching_alphabets_needs_support(self):
        parts = [((2, 8, 16, 20), None), ((19, 0, 8, 12), None)]
        tokens = [reader.token("v"), reader.token("2", "sup")]
        votes = np.zeros((2, len(reader.GLYPHS)))
        votes[0, reader.GLYPHS.index("ν")] = .95
        votes[1, reader.GLYPHS.index("2")] = 1.
        pairs = {role: (candidate, votes) for role, candidate in reader.script_candidates(parts)}
        detail = np.zeros(len(reader.GLYPHS))
        detail[reader.GLYPHS.index("v")] = .75
        parts = [(parts[0][0], detail), (parts[1][0], votes[1])]
        self.assertEqual(reader.check_pair(tokens, parts, pairs)[0], tokens)
        detail[reader.GLYPHS.index("ν")] = .20
        self.assertEqual(reader.check_pair(tokens, parts, pairs)[0][0], reader.token("ν"))

    @staticmethod
    def glyph(char, score=1.):
        votes = np.zeros(len(reader.GLYPHS))
        votes[reader.GLYPHS.index(char)] = score
        return votes

    def test_multi_letter_script_requires_consistent_baseline_and_role(self):
        for role, y, expected in (("sub", 22, "a_{mn}"), ("sup", 1, "a^{mn}")):
            tokens = [reader.token("a"), reader.token("m", role)]
            parts = [((2, 8, 15, 20), self.glyph("a")), ((18, y, 13, 10), self.glyph("m")),
                     ((33, y, 8, 10), self.glyph("n"))]
            self.assertEqual(reader.read_script_run(tokens, parts)["text"], expected)
            self.assertIsNone(reader.read_script_run(tokens + [reader.token("+")], parts))
            self.assertIsNone(reader.read_script_run(tokens, parts[:-1] + [((33, y, 8, 10), self.glyph("n", .4))]))
            # A second baseline letter must not be pulled into the script.
            parts[-1] = ((33, 8, 15, 20), self.glyph("n"))
            self.assertIsNone(reader.read_script_run(tokens, parts))

    def test_script_stem_needs_evidence_for_letter_instead_of_one(self):
        parts = [((2, 2, 15, 24), self.glyph("T"))]
        for x, c in enumerate("real"):
            parts.append(((18+9*x, 19, 8, 11), self.glyph(c)))
        tokens = [reader.token("T"), reader.token("r", "sub")]
        stem = self.glyph("1", .65) + self.glyph("l", .28)
        parts[-1] = ((45, 14, 5, 16), stem)
        self.assertEqual(reader.read_script_run(tokens, parts)["text"], "T_{real}")
        parts[-1] = ((45, 14, 5, 16), self.glyph("1", .99))
        self.assertEqual(reader.read_script_run(tokens, parts)["text"], "T_{rea1}")

    def test_descenders_and_ascenders_do_not_create_scripts(self):
        q = ((2, 2, 18, 28), self.glyph("q"))
        d = ((2, 2, 18, 28), self.glyph("d"))
        for base, y in ((q, 2), (d, 11)):
            self.assertGreater(reader.prose_support([base, ((22, y, 15, 19), self.glyph("u"))]), .8)
            self.assertFalse(reader.prose_support([base, ((22, y+5, 15, 19), self.glyph("u"))]))
        self.assertFalse(reader.prose_support([d, ((22, 11, 12, 19), self.glyph("2"))]))
        self.assertFalse(reader.prose_support([d, ((22, 2, 16, 28), self.glyph("l"))]))

    def test_lost_script_requires_independent_confirmation_of_base_and_mark(self):
        glyphs = np.full((1, len(reader.GLYPHS)+1), -20.)
        glyphs[0, reader.GLYPHS.index("L")+1] = 0
        roles = np.array([[0., -20., -20.]])
        parts = [((2, 2, 18, 20), self.glyph("L")), ((21, 18, 9, 10), self.glyph("r", .55))]
        def decode(letter, confidence):
            votes = np.stack([self.glyph(letter), self.glyph("z", confidence)])
            pairs = {role: (c, votes) for role, c in reader.script_candidates(parts)}
            return reader.decode(glyphs, roles, parts, pair=pairs)[0]["text"]
        self.assertEqual(decode("L", .99), "L_{z}")
        self.assertEqual(decode("T", .99), "L")
        self.assertEqual(decode("L", .89), "L")

    def test_script_baseline_accounts_for_tails(self):
        parts = [((2, 2, 16, 28), self.glyph("f")), ((20, 3, 13, 10), self.glyph("n")),
                 ((34, 3, 12, 14), self.glyph("p"))]
        tokens = [reader.token("f"), reader.token("n", "sup")]
        self.assertEqual(reader.read_script_run(tokens, parts)["text"], "f^{np}")

    def test_tall_index_can_resolve_case_only_with_shape_support(self):
        tokens = [reader.token("X"), reader.token("2", "sub")]
        base = self.glyph("X", .4) + self.glyph("x", .6)
        pair = np.stack([self.glyph("X", .6)+self.glyph("x", .4), self.glyph("2")])
        for h, expected in ((20, "x_{2}"), (13, "X_{2}")):
            parts = [((2, 2, 22, 20), base), ((25, 10, 10, h), self.glyph("2"))]
            pairs = {role: (c, pair) for role, c in reader.script_candidates(parts)}
            self.assertEqual(reader.latex(reader.check_pair(tokens, parts, pairs)[0]), expected)

    def test_partial_derivative_has_independent_ink_support(self):
        glyphs = np.full((2, len(reader.GLYPHS)+1), -20.)
        roles = np.full((2, 3), -20.)
        roles[:, 0] = 0
        glyphs[0, reader.GLYPHS.index("δ")+1] = 0
        glyphs[0, reader.GLYPHS.index("∂")+1] = -1
        glyphs[1, reader.GLYPHS.index("E")+1] = 0
        shape = np.zeros((2, len(reader.GLYPHS)))
        shape[0, reader.GLYPHS.index("∂")] = 1.
        shape[1, reader.GLYPHS.index("E")] = 1.
        parts = [((3, 2, 18, 27), shape[0]), ((25, 4, 25, 26), shape[1])]
        self.assertEqual(reader.decode(glyphs, roles)[0]["text"], r"\delta E")
        self.assertEqual(reader.decode(glyphs, roles, parts)[0]["text"], r"\partial E")

    def test_numeric_reference_restores_only_an_isolated_baseline_dot(self):
        tokens = [reader.token(c) for c in "123"]
        parts = []
        for i, t in enumerate(tokens):
            p = np.zeros(len(reader.GLYPHS))
            p[(t-1)//3] = 1.
            parts.append(((2+16*i, 4, 8, 20), p))
        image = np.zeros((1, 32, 128), np.float32)

        def read():
            glyphs = np.zeros((3, len(reader.GLYPHS)+1))
            return reader.latex(reader.refine_expression(tokens, range(3), glyphs, parts, image))

        self.assertEqual(read(), "123")
        image[0, 10:13, 13:16] = 1
        self.assertEqual(read(), "123")
        image.fill(0)
        image[0, 21:24, 13:16] = 1
        self.assertEqual(read(), "1.23")
        self.assertEqual(reader.latex(tokens), "123")
        image[0, 21:24, 10:13] = 1
        self.assertEqual(read(), "123")

    def test_long_expression_requires_alignment_and_preserves_role(self):
        text = [reader.token("x"), reader.token("Z", "sup"), reader.token("+"), reader.token("t")]
        g = np.zeros((4, len(reader.GLYPHS)+1))
        parts = []
        for i, c in enumerate("x2+t"):
            p = np.zeros(len(reader.GLYPHS))
            p[reader.GLYPHS.index(c)] = .99
            parts.append(((3+12*i, 4, 9, 20), p))
        self.assertEqual(reader.refine_expression(text, range(4), g, parts[:-1], None), text)
        corrected = reader.refine_expression(text, range(4), g, parts, None)
        self.assertEqual(reader.latex(corrected), "x^{2}+t")

    def test_variants_need_agreement_and_preserve_prose_gate(self):
        original = {"math": .90, "readings": [{"text": "x^{1}", "confidence": .61}]}
        other = {"math": .99, "readings": [{"text": "x^{i}", "confidence": .89}]}
        self.assertEqual(reader.consensus(original, [other]), original)
        answer = reader.consensus(original, [other, other])
        self.assertEqual(answer["math"], original["math"])
        self.assertEqual(answer["readings"], other["readings"])
        for score in (.15, .80, .8999):
            prose = dict(original, math=score)
            self.assertEqual(reader.consensus(prose, [other, other]), prose)
        weak = dict(other, math=.89)
        self.assertEqual(reader.consensus(original, [weak, weak]), original)
        matching = dict(original, math=.85)
        self.assertEqual(reader.consensus(original, [other, other, matching, matching]), original)
        image = np.zeros((1, 32, 128), np.float32)
        image[:, 2:30, 124:126] = 1.
        for variant in reader.scan_variants(image):
            self.assertGreater(variant.max(), 0.)
            self.assertEqual(variant.shape, image.shape)

    def test_touching_scripts_need_both_classifiers_to_confirm_the_original(self):
        image = np.zeros((1, 32, 128), np.float32)
        image[0, 3:25, 2:19] = 1.
        image[0, 16:30, 21:30] = 1.
        image[0, 19, 19:21] = .55
        self.assertEqual(len(reader.separate_glyphs(image)), 1)
        self.assertEqual(reader.touching_pair(image)[0], 1)
        original = {"math": .99, "readings": [{"text": "B_{3}", "confidence": .68}]}
        retry = {"math": .99, "readings": [{"text": "R_{3}", "confidence": .85}]}

        class FakeSession:
            def __init__(self, symbol):
                self.symbol = symbol

            def run(self, names, inputs):
                def logits(text):
                    scores = np.full((2, len(reader.GLYPHS)), -20.)
                    for j, c in enumerate(text):
                        scores[j, reader.GLYPHS.index(c)] = 0.
                    return scores
                return logits("B3"), logits(self.symbol+"3")[None]

        check = reader.Reader.__new__(reader.Reader)
        for symbol, expected in (("B", original), ("R", retry)):
            check.session = FakeSession(symbol)
            chosen = [retry]
            check._verify_touching([image], [original], chosen)
            self.assertEqual(chosen, [expected])
        image[0, 19, 19:21] = 1.
        self.assertIsNone(reader.touching_pair(image))
        image[0, 19, 19:21] = 0.
        self.assertIsNone(reader.touching_pair(image))

    def test_whole_crop_checks_case_position_and_changed_letter(self):
        def distribution(c, p):
            scores = np.zeros(len(reader.GLYPHS), np.float32)
            scores[reader.GLYPHS.index(c)] = p
            return scores

        def output(text):
            return {"math": .99, "readings": [{"text": text, "confidence": .68}]}

        pair = output("H_{n}")
        role = np.asarray([0., 1., 0.])
        body = distribution("H", 1.)
        new = distribution("m", .94)
        old = distribution("n", .96)
        evidence = {1: ((body, old), (body, old), [1., .3, .46, .5])}
        ranked = reader.rank_pairs(pair, (body, new, role), [], evidence)
        self.assertEqual([x["text"] for x in ranked["readings"]], ["H_{n}", "H_{m}"])
        self.assertEqual(pair, output("H_{n}"))
        confirmed = {1: ((body, new), (body, new), [1., .3, .46, .5])}
        ranked = reader.rank_pairs(pair, (body, new, role), [], confirmed)
        self.assertEqual([x["text"] for x in ranked["readings"]], ["H_{m}", "H_{n}"])
        self.assertLess(ranked["readings"][0]["confidence"], .95)
        for item in (output("H_{mn}"), output("H^{n}"), output("H_{n}+1"),
                     {**pair, "math": .65}, {"math": .99, "readings": []}):
            self.assertEqual(reader.rank_pairs(item, (body, new, role), [], confirmed), item)
        self.assertEqual(reader.parse_pair(r"\lambda _{\gamma}"), ("λ", "γ", 1))
        self.assertIsNone(reader.parse_pair(r"x_{\unknown}"))
        case = distribution("c", .99)
        evidence = {1: ((body, case), (body, distribution("c", .8)), [1., .3, .70, .5])}
        choice = reader.rank_pairs(output("H_{C}"), (body, case, role), [], evidence)
        self.assertEqual(choice["readings"][0]["text"], "H_{C}")

    def test_book_hint_can_complete_a_pair_only_with_visual_support(self):
        glyphs = np.zeros((2, len(reader.GLYPHS)))
        glyphs[0, reader.GLYPHS.index("E")] = 1.
        glyphs[1, reader.GLYPHS.index("γ")] = .75
        votes = (*glyphs, np.array([0., .999, .001]))
        value = {"math": .99, "readings": [{"text": "E", "confidence": .88}]}
        proposal = reader.hinted_pair(value, votes, votes, "E_γ")
        self.assertEqual(proposal["readings"][0]["text"], r"E_{\gamma}")
        self.assertLess(proposal["readings"][0]["confidence"], .95)
        self.assertEqual(proposal["readings"][1], value["readings"][0])
        for hint in ("", "E^γ", "E_y", "A_γ", "E_00"):
            self.assertIs(reader.hinted_pair(value, votes, votes, hint), value)
        for other in ({"math": .79, "readings": []},
                      {"math": .99, "readings": [{"text": "E+i"}]}):
            self.assertIs(reader.hinted_pair(other, votes, votes, "E_γ"), other)
        disagree = (*glyphs, np.array([0., .1, .9]))
        self.assertIs(reader.hinted_pair(value, votes, disagree, "E_γ"), value)

    def test_measured_position_can_resolve_repeated_disagreement(self):
        glyphs = np.zeros((2, len(reader.GLYPHS)))
        glyphs[0, reader.GLYPHS.index("σ")] = 1.
        glyphs[1, reader.GLYPHS.index("2")] = .98
        votes = (*glyphs, np.array([0., .001, .999]))
        value = {"math": .99, "readings": [{"text": r"\sigma _{4}", "confidence": .72}]}
        retry = {"math": .99, "readings": [{"text": r"\sigma ^{2}", "confidence": .90}]}
        evidence = {2: (glyphs, glyphs, [1., .3, .46, .5])}
        for retries, measured in (([retry], evidence), ([retry, retry], {})):
            self.assertIs(reader.verify_placement(value, votes, retries, measured, votes), value)
        revised = reader.verify_placement(value, votes, [retry, retry], evidence, votes)
        self.assertEqual(revised["readings"][0]["text"], r"\sigma ^{2}")
        self.assertEqual(revised["readings"][1], value["readings"][0])
        self.assertLess(revised["readings"][0]["confidence"], .95)
        weak = {"math": .99, "readings": [{"text": "G", "confidence": .88}]}
        self.assertIs(reader.verify_placement(weak, votes, [], evidence, votes), weak)

    def test_neural_ranking_requires_independent_evidence_for_a_power(self):
        glyphs = np.zeros((2, len(reader.GLYPHS)))
        glyphs[0, reader.GLYPHS.index("p")] = 1.
        glyphs[1, reader.GLYPHS.index("t")] = .99
        votes = (*glyphs, np.array([0., .001, .999]))
        value = {"math": .99, "readings": [{"text": "p^{i}", "confidence": .68}]}
        def rank(evidence, hint, scores):
            rows = reader.candidate_features(value, votes, [], evidence, votes, hint)
            self.assertEqual([x[0] for x in rows], [("p", "i", 2), ("p", "t", 2)])
            result = reader.choose_candidate(value, rows, np.asarray(scores), votes, [], evidence, votes, hint)
            self.assertLess(result["readings"][0]["confidence"], .95)
            return result["readings"][0]["text"]
        details = {2: (glyphs, glyphs, [1., .3, .46, .5])}
        self.assertEqual(rank({}, "", [.01, .99]), "p^{i}")
        self.assertEqual(rank(details, "", [.01, .99]), "p^{t}")
        self.assertEqual(rank({}, "p^t", [.03, .86]), "p^{t}")
        self.assertEqual(rank(details, "p^t", [.68, .90]), "p^{i}")
        self.assertEqual(rank({}, "p_t", [.01, .99]), "p^{i}")

    def test_wide_search_keeps_one_role_and_returns_only_five(self):
        body = np.linspace(.02, .0001, len(reader.GLYPHS))
        votes = (body, body[::-1], np.array([0., .999, .001]))
        value = {"math": .99, "readings": [{"text": "H_{i}", "confidence": .96}]}
        retry = {"math": .99, "readings": [{"text": "H_{4}", "confidence": .72}]}
        rows = reader.candidate_features(value, votes, [retry], {}, votes, "H_1", self.glyph("n"))
        pairs = [p for p, _ in rows]
        self.assertEqual(len(pairs), 24)
        self.assertEqual(len(set(pairs)), len(pairs))
        self.assertEqual(pairs[0], ("H", "i", 1))
        self.assertIn(("H", "4", 1), pairs)
        self.assertIn(("H", "1", 1), pairs)
        self.assertIn(("H", "n", 1), pairs)
        self.assertTrue(any(a != "H" for a, b, role in pairs))
        self.assertTrue(all((a == "H" or b == "i") and role == 1 for a, b, role in pairs))
        scores = np.linspace(.1, .9, len(rows))
        output = reader.choose_candidate(value, rows, scores, votes, [retry], {}, votes, "")
        self.assertEqual(output["readings"][0], value["readings"][0])
        self.assertEqual(len({r["text"] for r in output["readings"]}), 5)
        self.assertEqual(len(output["readings"]), 5)

    def test_weak_new_marks_do_not_discard_an_existing_base_alternative(self):
        readings = [{"text": "l_{2}", "confidence": .68},
                    {"text": "I_{2}", "confidence": .42, "alternate": "base"}]
        value = {"math": .99, "readings": readings}
        votes = (self.glyph("l"), self.glyph("2"), np.array([0., 1., 0.]))
        rows = [((a, b, 1), []) for a, b in ["l2", "I2", "lz", "lg", "la", "lZ"]]
        scores = np.array([.85, .01, .11, .13, .14, .16])
        result = reader.choose_candidate(value, rows, scores, votes, [], {}, votes, "")
        self.assertIn(readings[1], result["readings"])

    def test_review_confidence_is_conditional_on_one_glyph_and_position(self):
        first = {"text": "K_{a}", "confidence": .75}
        other = {"text": "K_{n}", "confidence": .34}
        value = {"math": .99, "readings": [first, other]}
        votes = (self.glyph("K"), self.glyph("n", .43), np.array([0., .999, .001]))
        def features(entry, specialist=None):
            return reader.book_features(value, entry, votes, [], {}, votes, specialist)
        score = reader.book_confidence(features(other, self.glyph("n", .8)))
        self.assertGreater(score, reader.REVIEW_THRESHOLD)
        self.assertLess(score, 1.)
        self.assertEqual(other["confidence"], .34)
        weak = dict(other, text="K_{x}")
        self.assertLess(reader.book_confidence(features(weak)), reader.REVIEW_THRESHOLD)
        for text in ("K^{n}", "W_{n}", "K_{nn}", "K_{a}"):
            self.assertIsNone(features(dict(other, text=text)))
        self.assertIsNone(features(dict(other, stem=True)))
        value["math"] = .89
        self.assertIsNone(features(other))
        value["math"] = .99
        first["text"] = "K"
        self.assertIsNotNone(features(other))
        self.assertIsNone(features(dict(other, text="W_{n}")))

    def test_partial_book_hint_keeps_other_glyph_and_checks_the_ink(self):
        votes = (self.glyph("E"), self.glyph("γ"), np.array([0., 1., 0.]))
        value = {"math": .99, "readings": [{"text": "E_{y}", "confidence": .62}]}
        def resolve(hint):
            return reader.resolve_glyph_hint(value, hint, votes, votes, {}, None)
        self.assertEqual(resolve("?_γ"), "E_γ")
        for bad in ("?^γ", "?_z", "?_?", "H_?", "?_", "?_99"):
            self.assertEqual(resolve(bad), "")
        value["readings"][0]["text"] = "F_{y}"
        self.assertEqual(resolve("E_?"), "E_y")
        value["readings"][0]["confidence"] = .96
        self.assertEqual(resolve("E_?"), "")
        value["readings"][0]["text"] = "E"
        self.assertEqual(resolve("?_γ"), "E_γ")
        value["math"] = .80
        self.assertEqual(resolve("?_γ"), "")

    def test_subscript_specialist_cannot_overrule_intact_mark_or_power(self):
        body = self.glyph("E")
        old, new = self.glyph("γ"), self.glyph("T")
        votes = (body, new, np.array([0., 1., 0.]))
        first = {"math": .99, "readings": [{"text": r"E_{\gamma}", "confidence": .65}]}
        rows = reader.candidate_features(first, votes, [], {}, votes, subscript=new)
        scores = np.array([.1, .46])
        def rank(measured, specialist):
            result = reader.choose_candidate(first, rows, scores, votes, [], measured, votes, "", specialist)
            self.assertLess(result["readings"][0]["confidence"], .95)
            return result["readings"][0]["text"]
        self.assertEqual(rank({}, None), r"E_{\gamma}")
        self.assertEqual(rank({}, new), "E_{T}")
        evidence = {1: ((body, old), (body, old), [1., .3, .46, .5])}
        self.assertEqual(rank(evidence, new), r"E_{\gamma}")
        _, supported = reader.subscript_scores(("E", "γ", 2), rows, scores, new, votes, votes, {})
        self.assertIsNone(supported)

    def test_recheck_requires_measured_position_and_independent_votes(self):
        body, digit, letter = self.glyph("D"), self.glyph("2"), self.glyph("z")
        votes = (body, digit, np.array([0., .999, .001]))
        detail = (body, self.glyph("z", .20))
        pair = (body, digit)
        measured = {1: (detail, pair, [.7, .4, .6, .45])}
        rows = [(("D", "z", 1), []), (("D", "2", 1), [])]
        soft_digit = self.glyph("2", .52) + self.glyph("z", .48)
        def rank(confidence=.72, hint="", specialist=soft_digit, evidence=measured, focused=votes):
            value = {"math": .99, "readings": [{"text": "D_{z}", "confidence": confidence}]}
            return reader.choose_candidate(value, rows, np.array([.48, .52]), votes, [],
                                           evidence, focused, hint, specialist)["readings"]
        revised = rank()
        self.assertEqual([entry["text"] for entry in revised], ["D_{2}", "D_{z}"])
        self.assertTrue(revised[0]["corroborated"])
        self.assertLess(revised[0]["confidence"], .95)
        for unchanged in (rank(.95), rank(hint="D_z"), rank(specialist=letter), rank(evidence={}),
                          rank(focused=(body, digit, np.array([0., .01, .99]))),
                          rank(evidence={1: ((body, letter), pair, [.7, .4, .6, .45])})):
            self.assertEqual(unchanged[0]["text"], "D_{z}")

    def test_relative_height_can_confirm_a_capital_on_a_second_view(self):
        body, index = self.glyph("Γ"), self.glyph("A")
        votes = (self.glyph("r", .6), index, np.array([0., 1., 0.]))
        original = ("r", "A", 1)
        retry = {"math": .99, "readings": [{"text": r"\Gamma _{A}", "confidence": .72}]}
        def check(ratio, retries):
            evidence = {1: ((votes[0], index), (body, index), [.7, .55, ratio, .45])}
            return reader.corroborated_pair(original, votes, retries, evidence, votes, index)
        self.assertEqual(check(.67, [retry])[0], ("Γ", "A", 1))
        self.assertIsNone(check(.96, [retry]))
        self.assertIsNone(check(.67, []))
        self.assertIsNone(check(.67, [dict(retry, math=.88)]))
        c = self.glyph("c")
        votes = (body, c, votes[2])
        evidence = {1: ((body, c), (body, c), [.7, .45, .6, .45])}
        retry = {"math": .99, "readings": [{"text": r"\Gamma _{C}", "confidence": .76}]}
        def case(retries):
            return reader.corroborated_pair(("Γ", "c", 1), votes, retries, evidence, votes, c)
        self.assertIsNone(case([retry]))
        self.assertEqual(case([retry, retry])[0], ("Γ", "C", 1))

    def test_relation_retry_needs_lowered_ink_and_two_complete_readings(self):
        def reading(text, confidence=.62):
            return {"math": .99, "readings": [{"text": text, "confidence": confidence}]}
        original = reading(r"3\leq 1")
        crop = np.zeros((1, 32, 128), np.float32)
        crop[0, 2:24, 2:14] = 1.
        crop[0, 9:24, 16:27] = 1.
        crop[0, 14:29, 29:38] = 1.
        self.assertEqual(list(reader.contrast_variants(crop)), [])
        crop[0, 17:20, 14:16] = .42  # faint bridges
        crop[0, 17:20, 27:29] = .42
        digits = reader.displaced_relation(crop, original)
        self.assertEqual(digits, ("3", "1"))
        self.assertEqual(reader.displaced_relation(crop, reading(r"3\in _{1}")), digits)
        self.assertIsNone(reader.displaced_relation(crop, reading(r"3\leq 1", .95)))
        self.assertIsNone(reader.displaced_relation(crop, reading(r"3\leq 12")))
        crop[0, :, 29:] = 0.
        crop[0, 2:24, 29:38] = 1.
        self.assertIsNone(reader.displaced_relation(crop, original))
        good = reading(r"3\epsilon _{1}")
        for alt in (reading(r"3\epsilon ^{1}"), reading(r"2\epsilon _{1}"), reading(r"3\epsilon _{0}"),
                    reading(r"3\in _{1}"), dict(good, math=.80), reading("3c_{1}")):
            self.assertIs(reader.verify_relation(original, digits, [good, alt]), original)
        revised = reader.verify_relation(original, digits, [good, original, good])
        self.assertEqual(revised["readings"][0]["text"], r"3\epsilon _{1}")
        self.assertTrue(revised["readings"][0]["corroborated"])
        self.assertEqual(revised["readings"][1], original["readings"][0])

    def test_missing_index_needs_agreement_or_stays_an_alternative(self):
        body, mark = self.glyph("K"), self.glyph("n")
        votes = (body, mark, np.array([0., 1., 0.]))
        value = {"math": .99, "readings": [{"text": "K", "confidence": .90}]}
        self.assertIs(reader.verify_placement(value, votes, [], {}, votes), value)
        recovered = reader.verify_placement(value, votes, [], {}, votes, mark)
        self.assertEqual(recovered["readings"][0]["text"], "K_{n}")
        self.assertLess(recovered["readings"][0]["confidence"], .95)
        contrary = (body, self.glyph("m"))
        evidence = {1: (contrary, contrary, [1., .3, .46, .5])}
        isolated = reader.verify_placement(value, votes, [], evidence, votes, mark)
        self.assertEqual(isolated["readings"][0]["text"], "K_{m}")
        evidence[1] = (contrary, (body, self.glyph("m", .91)), [1., .3, .46, .5])
        self.assertIs(reader.verify_placement(value, votes, [], evidence, votes, mark), value)
        options = reader.missing_alternatives(value, votes, votes, evidence, self.glyph("j"))
        self.assertEqual([x["text"] for x in options["readings"]], ["K", "K_{n}"])
        self.assertIs(reader.missing_alternatives(value, votes, votes, {}, mark), value)

    def test_candidate_list_is_bounded_unique_and_marks_new_bases(self):
        scores = np.zeros((2, len(reader.GLYPHS)))
        scores[0, :2] = [.62, .38]
        scores[1, 2:5] = [.50, .30, .20]
        votes = (*scores, np.array([0., .999, .001]))
        first = {"math": .99, "readings": [{"text": "a_{f}", "confidence": .98}]}
        retries = [{"math": .99, "readings": [{"text": "a_{"+s+"}", "confidence": .6}]}
                   for s in "ghhj"]
        rows = reader.rank_pairs(first, votes, retries, {})["readings"]
        self.assertEqual(len(rows), 5)
        self.assertEqual(len({entry["text"] for entry in rows}), 5)
        self.assertEqual(rows[0], first["readings"][0])
        other = reader.rank_pairs(first, votes, [], {})["readings"]
        self.assertTrue(any(x.get("alternate") == "base" and x["text"] == "b_{f}" for x in other))
        first["readings"][0]["stem"] = True
        self.assertEqual(reader.rank_pairs(first, votes, retries, {}), first)

    def test_edge_fragment_requires_a_separate_sliver_after_a_script(self):
        image = np.zeros((1, 32, 128), np.float32)
        image[0, 3:25, 2:19] = 1.
        image[0, 16:30, 21:30] = 1.
        self.assertIsNone(reader.edge_fragment(image))
        clean = image.copy()
        image[0, 21:25, 35] = 1.
        np.testing.assert_array_equal(reader.edge_fragment(image), clean)
        self.assertEqual(image[0, 22, 35], 1.)
        image[0, 21:25, 34:37] = 1.
        self.assertIsNone(reader.edge_fragment(image))
        image[0, 21:25, 34:37] = 0.
        image[0, 23:25, 35:37] = 1.
        self.assertIsNone(reader.edge_fragment(image))
        image[0, 23:29, 35] = 1.
        self.assertIsNone(reader.edge_fragment(image))

    def test_missing_index_needs_local_support_or_a_full_retry(self):
        body = np.zeros(len(reader.GLYPHS))
        mark = np.zeros_like(body)
        body[reader.GLYPHS.index("I")] = .98
        mark[reader.GLYPHS.index("Y")] = .99
        confirmed = {1: ((body, mark), (body, mark), [.5, .5, .6, .5])}
        votes = (body, mark, np.array([0., .999, .001]))
        single = {"math": .99, "readings": [{"text": "I", "confidence": .90}]}
        empty = {"math": .99, "readings": []}
        ranked = reader.rank_pairs(single, votes, [], confirmed)
        self.assertEqual(ranked["readings"][0]["text"], "I_{Y}")
        self.assertLess(ranked["readings"][0]["confidence"], .95)
        self.assertEqual(reader.rank_pairs(single, votes, [], {}), single)
        self.assertEqual(reader.rank_pairs(empty, votes, [], confirmed), empty)
        recovered = reader.rank_pairs(empty, votes, [ranked], {})
        self.assertEqual(recovered["readings"][0]["text"], "I_{Y}")

    def test_blank_or_orphan_is_not_math(self):
        self.assertEqual(reader.latex([reader.token("2", "sub")]), "")
        self.assertEqual(reader.decode(np.zeros((3, len(reader.GLYPHS)+1)), np.zeros((3, 3))), [])
        image = Image.new("L", (40, 20), 255)
        with self.assertRaises(ValueError):
            reader.prepare(image)
        ImageDraw.Draw(image).rectangle((2, 5, 37, 17), fill=0)
        before = image.tobytes()
        self.assertEqual(reader.prepare(image).shape, (1, 32, 128))
        self.assertEqual(image.tobytes(), before)


@unittest.skipUnless(training, "requires training dependencies")
class NetworkTests(unittest.TestCase):
    def test_bundled_model_is_batch_independent(self):
        try:
            import train_inline_glyphs as detail
            import train_inline_pairs as pairs
        except ImportError as exc:
            self.skipTest(str(exc))
        torch.manual_seed(38)
        torch.set_num_threads(1)
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            sequence = root / "reader.onnx"
            training.export(training.InlineMath(), sequence)
            glyphs = root / "letters.onnx"
            torch.onnx.export(detail.classifier().eval(), torch.zeros(1, 1, 24, 24), str(glyphs),
                              opset_version=17, input_names=["ink"], output_names=["symbols"],
                              dynamic_axes={"ink": {0: "parts"}, "symbols": {0: "parts"}})
            deployed = root / "combined.onnx"
            detail.bundle(sequence, onnx.load(glyphs), deployed)
            combined = reader.Reader(deployed)
            blank = np.zeros((1, 32, 128), dtype=np.float32)
            pair = blank.copy()
            pair[0, 3:25, 4:18] = pair[0, 16:30, 21:28] = 1
            single = combined.read([blank])[0]
            self.assertEqual(single["readings"], reader.Reader(sequence).read([blank])[0]["readings"])
            mixed = combined.read([pair, blank, pair])
            self.assertEqual(mixed[0], mixed[2])
            self.assertAlmostEqual(mixed[1]["math"], single["math"], places=5)
            with self.assertRaises(ValueError):
                detail.bundle(deployed, onnx.load(glyphs), root / "bad.onnx")

            with_pairs = root / "paired.onnx"
            pairs.bundle(deployed, pairs.PairReader(), with_pairs)
            paired = reader.Reader(with_pairs)
            self.assertTrue(paired.pairs)
            self.assertFalse(combined.pairs)
            self.assertEqual(paired.read([blank])[0], single)
            results = paired.read([pair, blank, pair])
            self.assertEqual(results[0], results[2])
            self.assertAlmostEqual(results[1]["math"], single["math"], places=5)
            self.assertAlmostEqual(results[0]["math"], mixed[0]["math"], places=5)
            with self.assertRaises(ValueError):
                pairs.bundle(with_pairs, pairs.PairReader(), root / "bad.onnx")

    def test_glyph_training_uses_only_reviewed_single_crops_or_explicit_boxes(self):
        try:
            import train_inline_glyphs as detail
        except ImportError as exc:
            self.skipTest(str(exc))
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder)
            Image.new("L", (20, 20), 0).save(path / "word.png")
            item = {"image": "word.png", "split": "train", "reviewed": True,
                    "references": [{"role": "base", "text": "x"}]}
            manifest = path / "glyphs.json"
            manifest.write_text(json.dumps([item, dict(item, reviewed=False), dict(item, split="test"),
                                            dict(item, references=item["references"]*2),
                                            dict(item, references=[{"text": "z", "box": [1, 2, 5, 9]}])]))
            glyphs = list(detail.training_images(manifest))
            self.assertEqual([(c, ink.shape) for c, ink in glyphs], [("x", (20, 20)), ("z", (7, 4))])

    def test_script_balance_and_complete_alphabet(self):
        greek = "ΑΒΓΔΕΖΗΘΙΚΛΜΝΞΟΠΡΣΤΥΦΧΨΩαβγδεζηθικλμνξοπρστυφχψω"
        alphabet = string.ascii_letters + greek
        for excess in ("sub", "sup"):
            data = [(None, [reader.token("x"), reader.token("i", excess), reader.token("2", excess)])]
            training.balance_scripts(data, random.Random(12), ["DejaVuSerif.ttf"])
            counts = np.sum([training.script_counts(labels) for _, labels in data], axis=0)
            self.assertEqual(counts[0], counts[1])
            for role in ("sub", "sup"):
                indices = {index for _, (base, index) in data[1:] if (index-1)%3 == reader.ROLES.index(role)}
                bases = {base for _, (base, index) in data[1:] if index in indices}
                self.assertTrue({reader.token(c) for c in alphabet} <= bases)
                self.assertTrue({reader.token(c, role) for c in alphabet} <= indices)
        self.assertEqual(reader.latex([reader.token("Θ"), reader.token("ξ", "sup")]), r"\Theta ^{\xi}")

    def test_checkpoint_score_rewards_rare_superscripts(self):
        class FakeReader:
            def read(self, images):
                return [{"math": 1., "readings": [{"text": image}]} for image in images]

        sub = [reader.token("x"), reader.token("i", "sub")]
        sup = [reader.token("x"), reader.token("k", "sup")]
        missed = training.score(FakeReader(), [("x_{i}", sub)]*10 + [("x^{K}", sup)])
        recovered = training.score(FakeReader(), [("x_{i}", sub)]*8 + [("x_{1}", sub)]*2 + [("x^{k}", sup)])
        self.assertEqual(missed["sup_exact"], 0)
        self.assertEqual(recovered["sup_exact"], 1)
        self.assertGreater(training.development_score([recovered]), training.development_score([missed]))

    def test_deployed_candidate_model_is_local_and_batch_independent(self):
        model = Path(__file__).resolve().parents[1]/"models"/"inline-book-paired.onnx"
        paired = reader.Reader(model)
        self.assertEqual(paired.candidates.get_providers(), ["CPUExecutionProvider"])
        self.assertEqual(paired.focus.get_providers(), ["CPUExecutionProvider"])
        self.assertEqual(paired.ranker.get_providers(), ["CPUExecutionProvider"])
        self.assertEqual(paired.subscript.get_providers(), ["CPUExecutionProvider"])
        def patch(body, mark):
            image = Image.new("L", (48, 40), 255)
            draw = ImageDraw.Draw(image)
            draw.text((1, 1), body, fill=0, font_size=26)
            draw.text((20, 16), mark, fill=0, font_size=16)
            return reader.prepare(image)
        pair = patch("G", "i")
        other = patch("T", "2")
        single = paired.read([pair])[0]
        batch = paired.read([other, pair, pair])
        for result in batch[1:]:
            self.assertAlmostEqual(result["math"], single["math"], places=5)
            self.assertEqual([x["text"] for x in result["readings"]],
                             [x["text"] for x in single["readings"]])
        self.assertIsNone(reader.candidate_image(np.zeros_like(pair)))
        self.assertEqual(reader.candidate_image(pair)[0].shape, (1, 32, 40))

    def test_deployed_stem_verifier_distinguishes_a_digit(self):
        path = Path(__file__).resolve().parents[1]/"models"/"inline-book-paired.onnx"
        paired = reader.Reader(path)
        self.assertIsNotNone(paired.stems)
        # A small hooked italic stem and a taller numeral with a serif.
        stem = [".##..", "####.", "#..#.", "..##.", ".##.#", ".####", "..##."]
        one = ["..##.", "####."] + ["..##."]*7 + ["#####"]

        def image(rows):
            return reader.fit_glyph(np.asarray([[255 if c == "#" else 0 for c in row]
                                                for row in rows], dtype=np.uint8))

        ink = np.stack([image(stem), image(one)])[:, None]
        scores = reader.probabilities(paired.stems.run(["stem"], {"ink": ink})[0])
        self.assertGreater(scores[0, 1], .75)
        self.assertLess(scores[1, 1], .1)

    def test_legacy_projection_and_reader(self):
        net = training.InlineMath()
        old = net.state_dict()
        width = len(reader.LEGACY_GLYPHS)+1
        for key in ("glyph.weight", "glyph.bias"):
            old[key] = old[key][:width].clone()
        migrated = training.InlineMath()
        migrated.resume(old)
        for key in ("glyph.weight", "glyph.bias"):
            torch.testing.assert_close(migrated.state_dict()[key][:width], old[key])
        self.assertGreater(migrated.glyph.out_features, width)
        deployed = reader.Reader(Path(__file__).resolve().parents[1]/"models"/"inline-book.onnx")
        self.assertIsNone(deployed.stems)
        self.assertEqual(len(deployed.read([np.zeros((1, 32, 128), dtype=np.float32)])), 1)

    def test_page_benchmark_keeps_indices_together_and_ignores_ambiguous_links(self):
        from benchmark_inline_pages import samples
        refs = [{"text": "a", "role": "base", "box": [0, 0, 10, 20]},
                {"text": "p", "role": "sub", "parent": 0, "box": [11, 12, 18, 28]},
                {"text": "q", "role": "sub", "parent": 0, "box": [19, 11, 26, 27]}]
        [(kind, labels, box)] = list(samples(refs))
        self.assertEqual((kind, reader.latex(labels), box), ("multi", "a_{pq}", (0, 0, 26, 28)))
        refs[-1]["role"] = "sup"
        self.assertFalse(list(samples(refs)))
        controls = [{"text": c, "role": "base", "box": [10*i, 0, 10*i+9, 20]}
                    for i, c in enumerate("word")]
        self.assertEqual(list(samples(controls)), [("prose", [], (0, 0, 19, 20))])

    def test_paired_scores_count_abstentions_and_regressions(self):
        labels = [reader.token("x"), reader.token("i", "sub")]
        rows = [(None, labels), (None, labels), (None, labels), (None, []), (None, [])]
        correct = {"math": .90, "readings": [{"text": "x_{i}"}]}
        wrong = {"math": .99, "readings": [{"text": "x^{i}"}, {"text": "x_{i}"}]}
        rejected = {"math": .89, "readings": [{"text": "x_{i}"}]}
        results = benchmark.outcomes(rows, [correct, wrong, rejected, correct, rejected])
        self.assertEqual(results, [True, False, False, False, True])
        self.assertEqual(benchmark.outcomes(rows, [correct, wrong, rejected, correct, rejected], top_k=5),
                         [True, True, False, False, True])
        with self.assertRaises(ValueError):
            benchmark.outcomes([], [], top_k=0)
        wrong["readings"][1].update(confidence=.27, book_confidence=.78)
        self.assertEqual(benchmark.review_coverage(rows, [correct, wrong, rejected, correct, rejected]),
                         {"correct_alternatives": 1, "above_cutoff": 0, "with_matching_book": 1})
        class FakeReader:
            def read(self, images):
                return [correct, rejected]
        self.assertEqual(training.score(FakeReader(), rows[:2])["exact"], 1)
        other_base = {"math": .9, "readings": [{"text": r"\Lambda _{i}"}]}
        details = benchmark.pair_details(rows, [other_base, wrong, rejected], range(3))
        self.assertEqual(details, {"count": 3, "base": 1, "position": 1, "position_and_index": 1})
        self.assertEqual(benchmark.paired([False, True, True, True, True], results),
                         {"count": 5, "correct": 2, "gained": 1, "lost": 3})

    def test_book_calibration_requires_both_outcomes_and_is_reproducible(self):
        from calibrate_inline_math import fit
        rows = [((1., .90), True, 2), ((1., .12), False, 4)]
        for invalid in ([], rows[:1], rows[1:]):
            with self.assertRaises(ValueError):
                fit(invalid)
        weights = fit(rows)
        self.assertEqual(weights, fit(rows))
        self.assertGreater(weights[1], 0.)

    def test_wide_reader_starts_with_compact_predictions_and_learns(self):
        torch.manual_seed(31)
        torch.set_num_threads(1)
        original = training.InlineMath().eval()
        wide = training.InlineMath(wide=True).eval()
        wide.resume(original.state_dict())
        batch = torch.rand(3, 1, 32, 128)
        for expected, actual in zip(original(batch), wide(batch), strict=True):
            torch.testing.assert_close(actual, expected)
        optimizer = torch.optim.AdamW(wide.parameters(), lr=.00025)
        labels = [[reader.token("x"), reader.token("i", "sub")],
                  [reader.token("x"), reader.token("2", "sup")], []]
        for step in range(2):
            optimizer.zero_grad()
            loss = training.objective(wide(training.augment(batch)), labels)
            loss.backward()
            # The output projection starts at zero. From the second step
            # onwards gradients also flow into the input projection.
            if step:
                for param in wide.detail.parameters():
                    self.assertTrue(torch.isfinite(param.grad).all())
                    self.assertGreater(param.grad.abs().sum(), 0)
            optimizer.step()
        restored = training.InlineMath(wide=True).eval()
        restored.resume(wide.state_dict())
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder) / "wide.onnx"
            training.export(restored, path)
            deployed = reader.Reader(path)
            for size in (1, 3):
                actual = deployed.session.run(None, {"image": batch[:size].numpy()})
                for expected, output in zip(wide(batch[:size]), actual, strict=True):
                    np.testing.assert_allclose(expected.detach().numpy(), output, atol=1e-5)
        bad = original.state_dict()
        del bad["context.weight"]
        with self.assertRaises(RuntimeError):
            wide.resume(bad)

    def test_backprop_and_dynamic_onnx_batch(self):
        torch.manual_seed(17)
        torch.set_num_threads(1)
        net = training.InlineMath()
        batch = torch.rand(3, 1, 32, 128)
        loss = training.objective(net(batch), [[reader.token("x"), reader.token("2", "sup")],
                                                [reader.token("H"), reader.token("i", "sub")], []])
        loss.backward()
        for layer in (net.features, net.sequence, net.glyph, net.role, net.context):
            for param in layer.parameters():
                self.assertTrue(torch.isfinite(param.grad).all())
                self.assertGreater(param.grad.abs().sum(), 0)
        with tempfile.TemporaryDirectory() as folder:
            model = Path(folder) / "model.onnx"
            training.export(net, model)
            deployed = reader.Reader(model)
            for size in (1, 3):
                actual = deployed.session.run(None, {"image": batch[:size].numpy()})
                for source, output in zip(net(batch[:size]), actual, strict=True):
                    np.testing.assert_allclose(source.detach().numpy(), output, atol=1e-5)

    def test_corrections_require_review_and_respect_split(self):
        with tempfile.TemporaryDirectory() as folder:
            path = Path(folder)
            image = Image.new("L", (50, 20), 255)
            ImageDraw.Draw(image).rectangle((3, 5, 44, 18), fill=0)
            image.save(path / "word.png")
            item = {"image": "word.png", "split": "train", "reviewed": True,
                    "references": [{"role": "base", "text": "x"}, {"role": "sub", "text": "i"}]}
            manifest = path / "samples.json"
            manifest.write_text(json.dumps([item, dict(item, reviewed=False), dict(item, split="test"),
                                            dict(item, references=[])]))
            rows = list(training.examples(manifest, "train"))
            self.assertEqual([reader.latex(labels) for _, labels in rows], ["x_{i}", ""])


if __name__ == "__main__":
    unittest.main()
