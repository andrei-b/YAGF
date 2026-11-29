# Formula refinement on scanned books

The Hardy and Thompson evaluation uses 30 manually checked crops from two scanned books. Neither book contributed training images. The training import also excludes the original integral-calculus holdout, duplicate crop hashes, and matching normalized labels from the reserved books. Both readers see the same archived crop pixels.

| Condition | Strict whole formulas | Ignoring final punctuation | Subscript edits (28 scripts) | Superscript edits (65 scripts) |
| --- | ---: | ---: | ---: | ---: |
| Pretrained UniMERNet | 6/30 | 18/30 | 8 | 12 |
| Targeted UniMERNet | 6/30 | 18/30 | 8 | 4 |
| Paddle | 12/30 | 21/30 | 4 | 6 |
| Replace Paddle with the available higher-resolution retry | 10/30 | 19/30 | 7 | 5 |
| Replace Paddle with the available row-aware retry | 12/30 | 21/30 | 4 | 6 |

The new rank-four checkpoint used 32 verified crops across seven books in a single local epoch. The training manifest selected repeated script and operator errors and correctly read examples. One selected crop exceeded the decoder token limit. The focused run reduced superscript edits while the count of correct complete formulas stayed level.

Higher-resolution retries covered 12 crops, including all four multiline cases. Ten yielded complete higher-resolution readings and one yielded a row-wise candidate. Holding the primary reader fixed at UniMERNet, the higher-resolution alternatives recovered one additional whole expression and regressed none when ignoring final punctuation. The row-wise candidate reduced the superscript edit count from 12 to 11 and left the whole-formula score at 18/30. The comparison in the table measures replacing a Paddle reading with a UniMERNet retry.

## Candidate selection with context

The comparison prepares both readers' candidates, preserving their order across the two groups. Both requests use the same crop. The second request adds locally recognized text around the masked target and nearby OCR formulas. The selector sees numbered candidates and can choose one or abstain. Scoring compares changes against the primary reader and records failed AI calls separately. The configured text-only endpoint rejected image requests, so the recorded calls supply no vision-selection accuracy result.

```sh
run=build/formula-archive-refinement
python3 tools/archive_formula_study.py prepare "$run/pilot-plan.json" \
  --dataset build/formula-pilot/dataset --archive build/formula-pilot/books \
  --primary build/formula-pilot/paddle.json --second build/formula-pilot/unimernet.json \
  --heldout-book Hardy --base-size 1500
python3 tools/archive_formula_study.py compare "$run/pilot-plan.json" "$run/vision" \
  --ai-endpoint "$VISION_ENDPOINT" --ai-model "$VISION_MODEL"
```

Run the comparison again against the same output directory to continue after interruption. Use `--retry-errors` to repeat failed requests against the same endpoint. The scorer can use `--baseline paddle` and `--katex /path/to/katex.min.js` to report fixes, regressions, and ordered character-script errors alongside whole-formula results.

## High-resolution crop retries

`formula_tool.py read --retry-detail` re-renders the PDF at twice the initial DPI and remaps the crop edges outward. The retry tightens the crop around its ink, keeps the primary result in `latex`, and records optional standard-size, enlarged UniMERNet, and row-wise alternatives in `crop_retry`. If ink touches a vertical edge, the result flags the crop for review and skips row reassembly. Row reassembly requires readings for all detected bands. Use `--compare-reading` to supply a second saved result for the same crop when asking an AI model to choose. The HTML review shows all available alternatives.

```sh
"$YAGF_UNIMERNET_PYTHON" tools/archive_formula_study.py retry \
  "$run/pilot-plan.json" "$run" --limit 12 --no-enlarged
```

## Select targeted training examples

The selector mines missing or incorrect scripts, detached limits, dropped rows, and a few other recurring errors from verified archive crops. An error must recur across two eligible books before contributing training examples. The manifest also includes controls from correctly recognized expressions. Each selected image retains its verified LaTeX label.

```sh
python3 tools/archive_formula_training.py "$run/train.json" \
  --dataset build/math-retry/verified --dataset build/math-detectors/confirm/verified \
  --reserved-dataset build/formula-pilot/dataset --predictions build/formula-tool/unimernet.json \
  --heldout-book integralcalculus00philrich --katex "$KATEX" --per-error 7 --controls 10
"$YAGF_UNIMERNET_PYTHON" tools/train_unimernet_norm.py \
  "$YAGF_UNIMERNET_SOURCE" "$YAGF_UNIMERNET_WEIGHTS" "$run/train.json" "$run/checkpoint" \
  --rank 4 --epochs 1 --learning-rate 0.00015 --threads 2
```

## Twelve-scan machine-learning project

The twelve source images are sideways two-page spreads. The first layout pass found zero formulas. Rotating the copies clockwise and splitting each spread at its midpoint produced 24 upright book pages with 374 formula proposals. The verification sample contains nine crops from five spreads, transcribed from the images before OCR. This sample gives a second held-out check and does not measure detector recall over the full project.

| Reader | Strict whole formulas | Superscript edits (26 scripts) | Spurious subscripts |
| --- | ---: | ---: | ---: |
| Pretrained UniMERNet | 6/9 | 10 | 0 |
| Targeted UniMERNet | 6/9 | 5 | 1 |
| Paddle | 7/9 | 2 | 0 |
