# Reading small symbols in scanned formulas

On 34 tightly located Old Scans Math formulas, UniMERNet made 16 superscript edits, 5 subscript edits and 7 arithmetic operator edits at its usual input size. Doubling the PDF render resolution recovered two whole formulas and lost two. A larger encoder input recovered two and lost five. Use the extra readings to review a doubtful symbol in the original scan. The desktop reader continues to use its usual input size.

| Reading | Superscript edits (88 reference scripts) | Subscript edits (24) | Operator edits (118) | Whole formulas correct (34) |
| --- | ---: | ---: | ---: | ---: |
| Usual PDF render and encoder | 16 | 5 | 7 | 9 |
| Double PDF render resolution | 20 | 5 | 7 | 9 |
| Double PDF render resolution and larger encoder input | 16 | 6 | 7 | 6 |

On integral calculus page 238, the usual reading gave both `y` and `a` an exponent of `3/2`. Both detail readings recovered `1/2` for each. On page `3_pg204`, the double-resolution render recovered the missing plus sign between two terms with ψ. Agreement can also reproduce a mistake. Both detail readings changed the correct `x^m` to `x^n` in an integral on page `1_pg72`. Across the three readings, 12 distinct formulas had at least one correct transcription. Selecting those readings required the references.

Three of the usual reader’s five subscript edits came from a single equation on page `3_pg204`. It read the three occurrences of subscript `x` as ω, ω and α. A separate case read subscript 3 as 8. The fifth edit introduced a subscript on an integral.

## Reread an individual subscript

On the 24 reference subscripts in the audit, a local rereader improved glyph identity from **20/24 to 23/24**. It recovered `x` after each of `f`, `φ` and `ψ`. On `ω₃` it ranked 3 just ahead of 8 and abstained. It preserved every correct reading. The test used manually selected rectangles around the base and its subscript. It measures glyph identity within known pairs. The spurious subscript on the integral falls outside this test.

| Test group | Pairs | UniMERNet on pair only, correct | Exemplar matches offered | Correct matches | Usual formula reading with matches applied |
| --- | ---: | ---: | ---: | ---: | ---: |
| Audited pairs, pages 101 and 204 | 24 | 17 | 13 | 13 | 23/24 |
| Additional pairs, page 634 | 16 | 3 | 4 | 4 | Unmeasured |

All three pages came from the same book. The 20 labeled comparison glyphs came from pages 94 and 199. They cover 1, 2, 3, 8, x, y, α and ω. The test included four occurrences of z or t, which the comparison set omitted. The rereader abstained on all four. The audited pages informed development of the crop geometry and shape comparison. The page 634 check used the finished settings and illustrates the lower coverage on another page. [Selected pairs, predictions and outcomes](data/subscript-pairs.tsv) · [Labeled comparison glyphs](data/subscript-exemplars.tsv)

To check the first disputed `x`, run the following from the repository with the Old Scans Math PDFs in `$SCANS`. The command uses Python with NumPy, Pillow and OpenCV, plus Poppler’s `pdftoppm`.

```sh
python3 tools/reread_formula_subscripts.py "$SCANS/3_pg204.pdf" \
  --exemplars docs/benchmarks/data/subscript-exemplars.tsv \
  --pair 732 344 777 399
```

The result gives the proposed label and the pixel rectangle of the isolated glyph. A null `suggested` means retain the current reading. To reproduce a whole page of reviewed pairs, replace `--pair 732 344 777 399` with `--pairs docs/benchmarks/data/subscript-pairs.tsv`. The reader uses only the PDF, page and coordinates from the pair table.

For another book, make an exemplar TSV in the same format using isolated, labeled glyphs from that book. Include easily confused letters and digits. A suggestion requires support from at least two distinct boxes for its label. Coordinates refer to a page rendered with `pdftoppm -gray -scale-to 2900` by default. Use a rectangle around **both** the base and the subscript for each query. Repeat `--pair` for multiple selections. For multi-page PDFs, specify a one-based `--page` and add a one-based `page` column to the exemplar TSV.

The base establishes the relative position and size of the small mark. The reader isolates a separate lower-right ink component, preserves its aspect ratio and compares its shape with the labeled glyphs. It abstains when ink is joined, evidence is weak, or another label scores too closely. Suggestions are available through the command line for review.

## Reread a formula

Run the following command with the Python environment, MinerU checkout and UniMERNet weights configured for YAGF. It uses Poppler’s `pdftoppm`. Supply a local KaTeX JavaScript bundle and Node.js for the symbol comparison. The four pixel edges refer to the base render with its long edge at 1450 pixels. For a multi-page PDF, pass the one-based page number with `--page`.

```sh
"$YAGF_UNIMERNET_PYTHON" tools/reread_formula_symbols.py "$SCANS/2_pg238.pdf" \
  --box 649 111 795 147 --enlarged --katex "$SCANS/official/katex.min.js"
```

The JSON contains the usual and detail LaTeX readings, the mapped crop edges and the changed symbols in reading order. Each script entry gives its placement, base and content. For example, `["sup", "y", "mfrac(1,2)"]` denotes a one-half exponent on `y`. Repeat `--box` for multiple expressions on the same page. Omit `--enlarged` for the two-render comparison.

The `agreed_symbol_change` flag marks a change when both detail readings return identical LaTeX, they differ from the usual reading on a tracked symbol, and the surrounding notation matches after removing scripts and tracked operators. This flagged two formulas. One gained two correct exponents and one lost a correct exponent. Treat the flag as a prompt to inspect the scan.

## Measurement

The sample contains every [audited full-page output](old-scans-full-page.md) with at least 95% reference ink coverage and intersection over union of at least 0.5. It covers nine scanned pages from five books. The study used the same physical crop for each reading and rounded its edges outward when mapping to the larger render. The base and detail page renders had long edges of 1450 and 2900 pixels. The usual encoder canvas was 192 × 672 pixels, and the enlarged canvas was 256 × 896 (height × width). All readings used pretrained UniMERNet small 2503 on CPU, greedy decoding, a 256-token limit and a 40-second decode budget. The two standard-canvas views shared a batch. The enlarged view was decoded separately. All 102 readings produced parseable formulas.

The symbol scorer converts each reference and reading to presentation MathML with the benchmark’s KaTeX. It compares the ordered superscript and subscript sequences separately. A script includes the base to which it is attached, so a wrong base also costs an edit. It separately compares the operator sequence for `+ − = × ÷ ⋅ ± ∓ /`, including operators inside scripts. An operator moved between terms can retain its place in that sequence and escape this metric. Each insertion, deletion or substitution costs one edit. A missing operator inside an exponent can affect both columns. Whole-expression correctness uses the bidirectional rendered comparison from the full-page study.

The TSV records source rectangles, references, all three LaTeX readings, per-crop symbol edits and whole-formula scores. The symbol scores can be reproduced locally from this file. [Per-formula data](data/formula-small-symbols.tsv) · [Symbol scorer](../../tools/benchmark_formula_symbols.py)

```sh
python3 tools/benchmark_formula_symbols.py docs/benchmarks/data/formula-small-symbols.tsv scores.json \
  --modes normal detail enlarged --katex "$SCANS/official/katex.min.js"
```

## Reread scripts across a book

`formula_tool.py book` runs an optional second pass with UniMERNet or Paddle. It
collects isolated script crops during the first pass. It labels them using
reviewed formulas, reviewed glyph boxes, or agreement with a different local
formula reader. A page's own glyphs are excluded when rereading that page.
Superscripts and subscripts share the shape matcher while keeping their original
positions and attachments.

Create a JSON manifest with one entry per source page. Image paths are relative
to the manifest. PDF pages use one-based `page` and optional `dpi` (default 300).
The boxes give left, top, right and bottom in rendered page pixels.

```json
{
  "book": "My calculus book",
  "pages": [
    {
      "source": "book.pdf",
      "page": 12,
      "split": "examples",
      "formulas": [
        {"id": "12-1", "box": [210, 340, 650, 413], "verified": "x^2+y^2+z^3+w^3=1"}
      ]
    },
    {
      "source": "book.pdf",
      "page": 13,
      "formulas": [
        {"id": "13-1", "box": [210, 370, 720, 445]}
      ]
    }
  ]
}
```

Omit `formulas` and pass `--layout-model` to detect the formulas automatically.
An `examples` page contributes examples only. A `test` page is reread with its
labels held out. The default `auto` lets a page contribute labels for use on
other pages. A page entry can also supply a `glyphs` array of reviewed crops
with a `box`, a one-character `label`, and a `role` of `sup` or `sub`.
The matcher proposes a change when two distinct crops support the same label
and their match is clearly better than the closest competing label.

```sh
"$YAGF_FORMULANET_PYTHON" tools/formula_tool.py book book.json paddle-first.json \
  --katex "$KATEX" --engine paddle --first-pass-only
"$YAGF_UNIMERNET_PYTHON" tools/formula_tool.py book book.json book-reread.json \
  --katex "$KATEX" --agreement paddle-first.json
```

The reader environments need Pillow, NumPy and OpenCV. KaTeX runs via local
Node.js. Automatic formula discovery also uses the layout model and ONNX
Runtime. A run with reviewed examples can omit `--agreement`. Use
`--first-pass` to reuse saved readings from the primary engine. [Formula reader setup](formula-tool.md#read-an-equation)

Each report stores the first LaTeX, the detected glyph crops and their boxes,
the temporary-image reread attempts, and the accepted LaTeX. `glyph_latex`
is a shape-based proposal for review when the glyph bank supports a change.
An automatic change requires a strong glyph match and OCR corroboration. The
second reader can corroborate the symbol on the original scan when both readers
align it to the same ink, base, and script position. The main reader can also
corroborate it on a reconstructed image. The experimental pass handles
isolated, single-character scripts in flat formulas. Touching glyphs, fractions,
nested scripts and uncertain placement are deferred.

### Learned stroke restoration and context

Add `--restore-strokes` to fit a small local model on the book's collected
glyphs. Its training views simulate reduced resolution, fading, blur, and
broken strokes. It restores observed ink inside the source glyph box and reruns
the selected engine on the full formula. The report records each reconstruction
attempt and its training crop count. A page's own examples are excluded.

`--rank-context` ranks close visual candidates using nearby first-pass
formulas. Add optional `context` text to a page or formula entry, or use
`--context-language eng` to collect adjacent prose locally with Tesseract.
To have a configured vision model rank the same candidates, pass
`--ai-endpoint` with `--ai-model`. The configured service receives the source
formula crop and the nearby text and formulas. Context results appear as
review suggestions. The report records the source of each automatic edit.

```sh
"$YAGF_UNIMERNET_PYTHON" tools/formula_tool.py book book.json book-reread.json \
  --katex "$KATEX" --agreement paddle-first.json \
  --restore-strokes --rank-context --context-language eng
```

### Scanned-book check

The pilot used example pages 94 and 199 and evaluated 14 formula crops on
pages 101, 204 and 634 of the same scanned book. The formula crops were supplied
in the manifest and script locations were detected within them. Pages 101 and
204 were used in the earlier small-symbol study. Evaluation labels were excluded
from the bank.

| UniMERNet reading | Subscript edits (37 references) | Superscript edits (2 references) |
| --- | ---: | ---: |
| First pass | 10 | 1 |
| Plain 2× upscaling on eligible crops | 9 | 1 |
| Glyph suggestions using subscripts only | 7 | 1 |
| Glyph suggestions using superscripts only | 10 | 1 |
| Glyph suggestions using both roles | 7 | 1 |
| Original exemplar-image reread | 10 | 1 |

The glyph bank suggested the correct `x` under all three bases on page 204.
UniMERNet kept misreading the reconstructed glyphs and no automatic change was
accepted on these crops. The glyph proposal also retained an unrelated stray
letter from the first pass. Paddle started with eight subscript edits and zero
superscript edits and had no accepted changes on the same crops.

In a separate shape-only check at the scan's larger
render size, with all subscript `2` exemplars withheld, the two superscript
`2` specimens supported one of three eligible subscript `2` queries. This
shows a transfer in shape matching and leaves the end-to-end benefit open.

### Second-reader and learned-restoration results

On the same 14 evaluation crops, the slot-level agreement pass reduced
subscript edits from **10 to 8**. The glyph bank and Paddle both identified
`x` for the subscripts on `f` and `ϕ` on page 204. The third proposed `x`
remained a review suggestion because Paddle read its base as `ϕ` and UniMERNet
read it as `ψ`. Superscript edits stayed at one. No correct readings changed,
and the corrected formula still had unrelated first-pass OCR errors.

The learned stroke model used 17 training glyphs from the two example pages.
In a separate simulated degradation check on 12 held-out scan glyphs and
48 views, mean absolute ink error fell from 0.205 to 0.155 on a 0–1 scale.
The real formula reread supplied no additional verified corrections. Local
context ranked the options for four ambiguous glyphs and left all four
unresolved because the nearby notation or prose did not distinguish them.
