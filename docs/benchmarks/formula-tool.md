# Local formula OCR and page layout

The standalone tool reads a selected equation as LaTeX or labels the blocks of a full page. It accepts a raster image or a PDF page and runs the configured models locally.

Use `formula_tool.py book` to collect small glyphs and try a second pass on formulas from the same book. [Book script rereading](formula-small-symbols.md#reread-scripts-across-a-book)

## Read an equation

For UniMERNet set `YAGF_UNIMERNET_SOURCE` to the MinerU checkout and `YAGF_UNIMERNET_WEIGHTS` to the local weights. For Paddle set `YAGF_FORMULANET_MODEL` to the installed PP-FormulaNet_plus-L directory. The two engines can run in separate Python environments. [UniMERNet setup](../user-guide.md#local-math-ocr) · [PP-FormulaNet worker setup](../../service/OCR_DISCOVERY.md#pp-formulanet_plus-l-worker)

```sh
"$YAGF_UNIMERNET_PYTHON" tools/formula_tool.py read equation.png
"$YAGF_UNIMERNET_PYTHON" tools/formula_tool.py read book.pdf --page 12 --dpi 300 \
  --box 210 340 950 470 --json
PADDLE_PDX_CACHE_HOME="$PWD/build/paddlex-cache" \
  "$YAGF_FORMULANET_PYTHON" tools/formula_tool.py read equation.png --engine paddle
```

`--box` takes left, top, right and bottom in pixels of the rendered page. The JSON result reports the one-based page number, model, LaTeX, the source rectangle as x, y, width and height, and a digest of the crop pixels.

For ambiguous notation, add `--ai-endpoint` and `--ai-model` to ask a vision model for a second reading. The request includes the selected crop and local OCR draft. With `read`, `--ai-context` adds an optional UTF-8 excerpt containing nearby prose or equations. With `layout --transcribe`, the tool instead supplies nearby recognized blocks and the containing paragraph when available. Use `YAGF_FORMULA_AI_TOKEN` for an endpoint that requires a bearer token.

```sh
python tools/formula_tool.py read equation.png --ai-context surroundings.txt \
  --ai-endpoint http://127.0.0.1:8080/v1/chat/completions --ai-model MODEL
```

Enabling the AI reread produces JSON. The `ai_review` field reports its proposed LaTeX, an unresolved status, or a request error. The original reader's result remains in `latex`. The `review` command displays successful readings side by side with the source crop.

For paired candidate selection, higher-resolution source retries, and targeted training results, see [Formula refinement on scanned books](archive-formula-refinement.md).

Save one `read --json` result per engine. The review command uses Node.js and a local KaTeX bundle to generate a self-contained HTML file with the crop, rendered alternatives and text fields for copying or editing LaTeX. For PDF input, use the same page and rendering DPI as in the reading commands.

```sh
python tools/formula_tool.py review equation.png \
  --reading unimernet-reading.json --reading paddle-reading.json \
  --katex "$SCANS/official/katex.min.js" > review.html
```

## Recognize page blocks locally

Use a Python environment with Pillow, NumPy and ONNX Runtime. Set `YAGF_LAYOUT_MODEL` to the pinned PP-DocLayoutV3 ONNX file or give its path with `--layout-model`. The checkpoint and the CPU layout backend are shared with the YAGF layout worker. [Model download and verification](../../service/README.md#ai-page-area-detection-on-the-jetson)

```sh
python tools/formula_tool.py layout scan.png --layout-model /path/to/inference.onnx > blocks.json
PADDLE_PDX_CACHE_HOME="$PWD/build/paddlex-cache" \
  "$YAGF_FORMULANET_PYTHON" tools/formula_tool.py layout book.pdf --page 12 \
  --layout-model /path/to/inference.onnx --transcribe --language rus+eng --engine paddle > blocks-with-ocr.json
```

Each block contains its specific model label, a broad content class, source rectangle, model score and reading-order value. Content classes are `text`, `mixed`, `math`, `table` and `picture`. Inline equations have their own `math` blocks and refer to their containing `mixed` block when one is available. `--transcribe` adds Tesseract text and LaTeX for those blocks, masking an assigned inline equation during text OCR so it is read once. Table and picture blocks retain their labels and geometry. The same CPU backend can also serve **AI page areas…** in YAGF at `http://127.0.0.1:8771`. [Run the local layout worker](../../service/README.md#ai-page-area-detection-on-the-jetson)

On the 62 previously verified Old Scans Math rectangles, the local layout model produced **52** crops covering at least 95% of the reference ink and **32** that also had intersection over union of at least 0.5. The dedicated PDF-Extract-Kit formula detector reached **53** and **36** on the same inputs. Both produced zero formula hits in the 11 reviewed prose regions. PP-DocLayoutV3 used a score threshold of 0.5. This audit measures formula-box placement.

## Compare formula readers

A dataset directory contains a `rules.jsonl` with one math rule per independently verified crop and its image in `images/<id>.png`. Each rule uses `id`, `type: "math"`, `math`, and a `book` or Internet Archive `url`. The benchmark accepts multiple directories. It uses image hashes to verify that readers received the same crops, puts every crop from the named book in the held-out split and rejects identical image files across splits.

```sh
common=(--dataset build/math-retry/verified
        --dataset build/math-detectors/confirm/verified
        --heldout-book integralcalculus00philrich)
"$YAGF_UNIMERNET_PYTHON" tools/benchmark_formula_crops.py predict build/formula-tool/unimernet.json "${common[@]}"
PADDLE_PDX_CACHE_HOME="$PWD/build/formula-tool/paddlex-cache" \
  "$YAGF_FORMULANET_PYTHON" tools/benchmark_formula_crops.py predict build/formula-tool/paddle.json \
  --engine paddle "${common[@]}"
"$BENCH_PYTHON" tools/benchmark_formula_crops.py score build/formula-tool/scores.json \
  build/formula-tool/unimernet.json build/formula-tool/paddle.json \
  --renderer "$SCANS/official/render.py" --chrome "$CHROME"
```

The strict score compares each crop only with its own verified LaTeX. Exact LaTeX or successful rendered comparison in both directions counts as correct. Reports include book, split, fractions, scripts, multiline expressions, missing readings and per-crop latency. Categories can overlap. The benchmark reports references the renderer could not score separately. Predictions are saved after each crop and `--resume` continues a run with matching inputs and settings. [Scoring setup](old-scans-full-page.md#reproduce-the-page-run)

To include either [Granite Docling V2 worker](../../service/README.md#granite-docling-v2), use its YAGF URL on the same crop set. Give each model its own label and output path.

```sh
python3 tools/benchmark_formula_crops.py predict granite-500m.json \
  --engine granite --granite-url http://127.0.0.1:8875 \
  --label granite-500m "${common[@]}"
```

### Recorded results

The run used 62 verified Old Scans Math crops and 44 verified crops from Bass, LNM 966 and Dudeney. All 106 references rendered successfully. The held-out volume was the integral-calculus book with Internet Archive ID `integralcalculus00philrich`. The split applies to this comparison, which used pretrained weights for both readers.

| Reader | Strict whole formulas | Strict held-out | Ignoring final punctuation | Held-out ignoring final punctuation | Median CPU time per crop |
| --- | ---: | ---: | ---: | ---: | ---: |
| UniMERNet small 2503 | 23/106 | 4/16 | 46/106 | 11/16 | 5.14 s |
| PP-FormulaNet_plus-L | 32/106 | 7/16 | 49/106 | 11/16 | 16.31 s |

The punctuation diagnostic uses `--ignore-terminal-punctuation` to remove one final comma, period or semicolon before comparing. Both engines had a correct reading for 35 of 106 crops under that diagnostic, and at least one had a correct reading for 60. Identifying the right alternative required the reference. Fractions scored 14/39 for each reader, and multiline expressions scored 1/8 for UniMERNet and 0/8 for Paddle. The CPU runs used two threads per reader and overlapped for part of the run. The timings describe this machine and exclude explicit model loading.

### Granite Docling V2 on Jetson AGX Orin

Both Granite models read the same 16 held-out integral calculus crops from the
previous test. The worker used BF16 on the Jetson GPU with PyTorch and Transformers
already on the device. Times include a request and response over the SSH tunnel
after model loading.

| Reader | Strict whole formulas | Median seconds per crop |
| --- | ---: | ---: |
| Granite Docling V2 500M | 12/16 | 2.58 |
| Granite Docling V2 2B | 9/16 | 4.16 |
| PP-FormulaNet_plus-L (earlier desktop CPU run) | 7/16 | 17.74 |
| UniMERNet small 2503 (earlier desktop CPU run) | 4/16 | 5.01 |

For the context check, each crop was located back on its source page. The 2B
model received the same formula pixels with additional nearby text and equations.
It returned one formula per wider crop. None of the returned formula boxes
reached 0.5 intersection over union with its target box. This test supports
using tight formula crops for automatic transcription on these pages.

On the full calculus page `2_pg238`, 500M reported 31 inline formulas inside
paragraphs and supplied no separate box for any of them. YAGF can retain these
paragraphs as Text + formulas blocks. Full-page inference took 52 seconds.

On a separate set of 10 verified crops containing 69 subscripts from two books,
the KaTeX script scorer counted 9 subscript edits for 2B, 20 for UniMERNet, 24
for PP-FormulaNet and 42 for 500M. Strict whole-formula scores were 2/10, 2/10,
1/10 and 0/10, respectively. Both complete readings from 2B were from the two
densest crops, which contained 39 of the 69 subscripts.

## Fine-tune a local checkpoint

Give the trainer a JSON array of rows with `image`, `latex` and `split: "train"`. Image paths are relative to the manifest. It fits the final decoder normalization and, when `--rank` is set, low-rank updates to the final decoder layer's cross-attention query and value projections. It merges the updates into a regular UniMERNet checkpoint directory.

```sh
"$YAGF_UNIMERNET_PYTHON" tools/train_unimernet_norm.py \
  "$YAGF_UNIMERNET_SOURCE" "$YAGF_UNIMERNET_WEIGHTS" verified-train.json output-checkpoint \
  --rank 8 --epochs 2 --learning-rate 0.0005 --threads 2
"$YAGF_UNIMERNET_PYTHON" tools/formula_tool.py read equation.png --unimernet-weights output-checkpoint
```

Use a distinct `--label` for each checkpoint in `benchmark_formula_crops.py predict` so the scorer can compare two runs of the same engine.

### Local fine-tuning result

The CPU run used 179 formula crops over two epochs. The training set contained 46 Old Scans Math crops from four books, 101 IBEM training crops and 32 YAGF regression crops. Four additional IBEM crops exceeded the 256-token limit. The evaluation used 60 separate verified crops from the calculus book, Bass, LNM 966 and Dudeney. The pretrained readings were checked against the same reference texts and image hashes. The exported checkpoint changed only the four intended tensors.

| Checkpoint | Strict whole formulas | Strict calculus book | Ignoring final punctuation | Calculus book ignoring final punctuation |
| --- | ---: | ---: | ---: | ---: |
| Pretrained UniMERNet small 2503 | 13/60 | 4/16 | 24/60 | 11/16 |
| Fine-tuned UniMERNet | 13/60 | 5/16 | 15/60 | 7/16 |

The adapted checkpoint gained nine strict passes and lost nine. Mean training token loss fell from 3.41 to 0.88. The evaluation supports using the pretrained checkpoint for general formula recognition.

## Timed transcription pilot

The pilot contains 30 verified formula crops from two original book scans that were absent from the preceding YAGF comparison and fine-tuning data. It uses 15 crops from G. H. Hardy's *A Course of Pure Mathematics* and 15 from Silvanus P. Thompson's *Calculus Made Easy*. The set contains 11 inline expressions, 15 single-row displays and four multiline expressions. Crops were checked against the printed equations before running the readers. [Hardy scan](https://commons.wikimedia.org/wiki/File:A_course_of_pure_mathematics_(IA_courseofpuremath00hardrich).pdf) · [Thompson scan](https://en.wikisource.org/wiki/File:Calculus_Made_Easy.pdf)

Each reviewer sees all 30 formulas once. They transcribe 15 manually and correct 15 starting from pretrained UniMERNet. A complementary assignment switches the conditions for a second reviewer. In assisted mode, the reviewer can reveal Paddle's reading and use it as a draft. Crop images and readings are embedded in a single offline HTML file. Reference LaTeX stays in the scoring data.

Open `pilot.html`, choose the assigned group, and use **Start formula** for each crop. The timer runs while the tab is visible and stops on submission or **Could not finish**. Completed trials can be resumed in the same browser. **Download results** exports JSON. The scorer checks final LaTeX against the corresponding reference and reports active editing time separately from active time plus recorded OCR latency. Crops submitted in both conditions also get a paired comparison. The automatic report compares minimum LaTeX token edits with typing the reference. That comparison estimates editing work.

```sh
run=build/formula-pilot
python tools/formula_pilot.py prepare "$run/dataset" "$run/unimernet.json" \
  "$run/paddle.json" "$run/pilot.html" --katex "$SCANS/official/katex.min.js"
"$BENCH_PYTHON" tools/formula_pilot.py report "$run/dataset" "$run/unimernet.json" \
  "$run/paddle.json" "$run/report.json" --renderer "$SCANS/official/render.py" \
  --chrome "$CHROME" --results group-a-results.json group-b-results.json
```

The input runs use `benchmark_formula_crops.py predict` with `--dataset build/formula-pilot/dataset --heldout-book Hardy`. Each pilot rule also records the crop kind, source PDF page and pixel rectangle. To score automatic recognition and the editing estimate before collecting timed submissions, omit `--results`.

### Automatic pilot results

| Crop type | UniMERNet | Paddle | Correct from either reader |
| --- | ---: | ---: | ---: |
| Inline | 7/11 | 9/11 | 9/11 |
| Single-row display | 11/15 | 11/15 | 13/15 |
| Multiline | 0/4 | 1/4 | 1/4 |
| All crops | 18/30 | 21/30 | 23/30 |

The score compares whole rendered expressions after allowing one final punctuation mark to be removed. Identifying when either reading was correct required the reference. UniMERNet's drafts required an estimated 384 LaTeX token edits, compared with 1,009 tokens to enter the references from scratch. Median CPU inference was 8.90 seconds for UniMERNet and 19.03 seconds for Paddle. Both readers used two CPU threads and overlapped for part of the run. Human editing time and final transcription accuracy require timed reviewer submissions.
