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

### Recorded results

The run used 62 verified Old Scans Math crops and 44 verified crops from Bass, LNM 966 and Dudeney. All 106 references rendered successfully. The held-out volume was the integral-calculus book with Internet Archive ID `integralcalculus00philrich`. The split applies to this comparison, which used pretrained weights for both readers.

| Reader | Strict whole formulas | Strict held-out | Ignoring final punctuation | Held-out ignoring final punctuation | Median CPU time per crop |
| --- | ---: | ---: | ---: | ---: | ---: |
| UniMERNet small 2503 | 23/106 | 4/16 | 46/106 | 11/16 | 5.14 s |
| PP-FormulaNet_plus-L | 32/106 | 7/16 | 49/106 | 11/16 | 16.31 s |

The punctuation diagnostic uses `--ignore-terminal-punctuation` to remove one final comma, period or semicolon before comparing. Both engines had a correct reading for 35 of 106 crops under that diagnostic, and at least one had a correct reading for 60. Identifying the right alternative required the reference. Fractions scored 14/39 for each reader, and multiline expressions scored 1/8 for UniMERNet and 0/8 for Paddle. The CPU runs used two threads per reader and overlapped for part of the run. The timings describe this machine and exclude explicit model loading.

## Timed transcription pilot

Use `tools/formula_pilot.py` to compare typing formulas from scratch with correcting OCR drafts. It builds one offline HTML file with the crops, saved readings and a KaTeX preview. The reference LaTeX stays with the scorer.

### Prepare a pilot

Use the [crop benchmark](#compare-formula-readers) to generate UniMERNet and Paddle predictions for the same dataset. Each rule needs a `book`, a `source_page` and a `kind` of `inline`, `display` or `multiline` in addition to the usual crop ID, type and reference. The tool checks the image hashes, books and references against both runs. Keep the dataset and predictions unchanged through scoring.

Use Python 3.11 or newer with Pillow. The [scoring setup](old-scans-full-page.md#reproduce-the-page-run) supplies the KaTeX bundle and renderer. Set `SCANS` to the directory containing `official/`, `BENCH_PYTHON` to the Python interpreter with the renderer dependencies and `CHROME` to the browser executable.

```sh
run=build/formula-pilot
python3 tools/formula_pilot.py prepare "$run/dataset" "$run/unimernet.json" \
  "$run/paddle.json" "$run/pilot.html" --katex "$SCANS/official/katex.min.js"
```

### Run and score a session

1. Give each reviewer `pilot.html` and assign **Group A** or **Group B**. Use a separate browser profile for each reviewer. Both groups see the same crops once each, with the manual and assisted assignments reversed.
2. Choose **Start formula** when ready. Manual trials start blank. Assisted trials start with a UniMERNet draft and offer **Show Paddle reading** and **Use as draft**.
3. Choose **Submit transcription** or **Could not finish**. Timing pauses while the tab is hidden. To resume after a completed trial, reopen the same file in the same browser profile and choose the same group. If browser storage is unavailable, download results before closing the page.
4. Choose **Download results**. Pass one JSON export per session to the scorer. Replace the example filenames below with the downloaded paths.

```sh
"$BENCH_PYTHON" tools/formula_pilot.py report "$run/dataset" "$run/unimernet.json" \
  "$run/paddle.json" "$run/report.json" --renderer "$SCANS/official/render.py" \
  --chrome "$CHROME" --results group-a-results.json group-b-results.json
```

Omit `--results` to score just the readers. The report separates active editing time from editing time plus recorded model latency. The paired comparison includes only crops submitted in both modes. Positive seconds saved mean assisted transcription was faster.

### Recorded automatic results

The pilot used 15 crops from G. H. Hardy’s *A Course of Pure Mathematics* and 15 from Silvanus P. Thompson’s *Calculus Made Easy*. [Hardy scan](https://commons.wikimedia.org/wiki/File:A_course_of_pure_mathematics_(IA_courseofpuremath00hardrich).pdf) · [Thompson scan](https://en.wikisource.org/wiki/File:Calculus_Made_Easy.pdf)

| Crop type | UniMERNet | Paddle | Correct from either reader |
| --- | ---: | ---: | ---: |
| Inline | 7/11 | 9/11 | 9/11 |
| Single-row display | 11/15 | 11/15 | 13/15 |
| Multiline | 0/4 | 1/4 | 1/4 |
| All crops | 18/30 | 21/30 | 23/30 |

The scorer compares rendered expressions after allowing one final punctuation mark to be removed. The last column counts crops where at least one draft matched the reference. Correcting UniMERNet drafts took an estimated minimum of 384 LaTeX token edits, compared with 1,009 tokens to enter the references from scratch. These figures measure automatic recognition and estimated editing work. Measuring reviewer speed and final accuracy requires timed submissions.
