# YAGF 3.0b

**AI-assisted OCR, mathematical formula recognition, and document review for Linux.**

Turn scanned books, PDFs, DjVu files, and photographed pages into editable text
and LaTeX. Combine local Tesseract with neural OCR engines, vision models, and
AI page-layout detection. Inspect each result against the original scan and
approve corrections before exporting your document.

## Capabilities

- **AI page understanding.** Detect text, formulas, tables, and pictures with
  PP-DocLayoutV3. Review detected regions and route text and equations to
  independently selected recognition models. Resplit a selected block with AI.
- **AI-assisted correction.** Ask a vision model to inspect an uncertain word or
  passage using its source crop, nearby text, and document context. Compare its
  suggested readings and choose which correction to apply.
- **Multiple OCR engines in one workspace.** Discover available models, choose
  separate text and formula engines, and run companion engines to compare their
  readings.
- **Native AI results.** Keep Markdown, table structures, formulas, figures,
  layout relationships, and model provenance alongside editable text. Models
  without word coordinates remain editable as blocks.
- **A complete math workflow.** Recognize equations as LaTeX, edit them with a
  live rendered preview, use supported Unicode formulas, and export LaTeX or
  typeset formulas in formatted PDFs.
- **Source-linked editing and review.** Select words or blocks directly on the
  scan, check spelling, work through a verification queue, and undo edits.
  Reviewed corrections survive recognition reruns when safely matched.
- **Page preparation and batch OCR.** Rotate, deskew, improve contrast, restore
  damaged scans, edit regions, and recognize individual blocks or entire books.
  Saved coordinate transforms preserve text and corrections as geometry changes.
  Import images, PDFs, DjVu files, scanner pages, and clipboard images. Open a
  JPEG 2000 scan, a folder of JP2 pages, or a ZIP of JP2 scans as one book.
- **Learning and evaluation.** Teach recurring symbol errors, adapt native OCR
  profiles from reviewed examples, and compare pipelines using CER/WER and timing
  measurements in the experiments window or `yagf2-benchmark` CLI.
- **Document export.** Export the current page or a whole document. Produce editable Word
  documents (.docx) with Pandoc, searchable or formatted PDFs, HTML, plain text,
  structured JSON, LaTeX documents, and portable projects. Optional host tools
  provide DjVu conversion and PDF/A export.

## Supported OCR engines and AI integrations

| Engine or model | Recognition / role | Integration |
| --- | --- | --- |
| **Tesseract** | Text OCR with installed language models | Local, default engine |
| **PaddleOCR** | Text OCR | Optional OCR service |
| **PP-OCRv6 small / medium** | Text OCR with explicit detection and recognition models | Optional Paddle service presets |
| **PaddleOCR-VL** | Vision-based text and formula recognition | Direct vision server or YAGF bridge |
| **GLM-OCR** | Text, formulas, and tables | Optional bridge to a running vision server |
| **LightOnOCR-3-0.8B** | Text, formulas, tables, and grounded page blocks | Optional bridge to a running vision server |
| **Unlimited OCR 2** | Page blocks and formula crops | Optional bridge to Baidu's GPU server or Qianfan API |
| **MinerU2.5-Pro** | Structured document extraction with block coordinates | Optional MinerU SDK bridge |
| **Chandra OCR 2** | Document text, math, tables, and layout | Optional Chandra SDK bridge |
| **docTR** | Text OCR and specialist readings for uncertain text | Optional OCR service |
| **docTR FormulaNet** | Formula crops to LaTeX | Optional formula-only docTR worker |
| **RapidOCR** | Text-line recognition with ONNX models | Optional OCR service |
| **Surya** | Text, mathematics, ordered layout blocks, and tables | Optional OCR service |
| **Kraken** | Text OCR with a selected recognition model | Optional OCR service |
| **Rapid LaTeX OCR** | Formula images to LaTeX | Optional local Python runtime |
| **FastIMR 0.7.0** | Printed equations, matrices and equation systems to LaTeX | Optional local CPU reader |
| **PP-FormulaNet_plus-L** | Dedicated formula recognition | Optional formula-only worker |
| **PP-DocLayoutV3** | AI page-region detection | Optional layout worker |
| **Adapted native OCR profiles** | Tesseract, Kraken, and configured PaddleOCR training/inference profiles | Native training worker |
| **OpenAI-compatible vision models** | AI-assisted word and passage review | User-configured vision service |

Choose text, formula, and layout models in **Tools → Recognition settings…**.
Services can run on the same computer or a separate inference host, including a
Jetson. Model weights and optional Python runtimes are installed separately;
PaddleOCR adaptation requires a configured native training environment. See
[OCR services](service/README.md), [model discovery](service/OCR_DISCOVERY.md),
and [native training](service/NATIVE_TRAINING.md) for setup.

Built with **Qt 6** and **C++23**.

![YAGF workspace with page thumbnails, detected text and formula regions, and the correction editor](docs/screenshots/document-workspace.png)

*A scanned mathematics book with source regions and recognized text shown side by side.*

![YAGF formula editor showing editable LaTeX and a rendered mathematical expression alongside the scanned page](docs/screenshots/formula-editor.png)

*Edit a recognized equation in LaTeX and inspect its rendered preview.*

## Install on Ubuntu

### Ubuntu package

Build a `.deb` on the Ubuntu release and architecture where it will be used:

```sh
git clone https://github.com/andrei-b/YAGF.git
cd YAGF
./packaging/install-build-deps-ubuntu.sh
./packaging/build-deb.sh
sudo apt install ./dist/yagf2_3.0~beta-1_amd64.deb
```

The builder detects the version and native architecture. The example filename is
for YAGF 3.0b on amd64. Debian uses `3.0~beta` so the final 3.0 release will
sort after the beta. On arm64, the builder produces an arm64 package. The package
installs the GUI, benchmark CLI, documentation, and optional service templates.
APT resolves the Qt/OpenCV libraries, Tesseract, and Poppler dependencies.

### AppImage

```sh
./packaging/build-appimage.sh
chmod +x dist/YAGF-3.0b-x86_64.AppImage
./dist/YAGF-3.0b-x86_64.AppImage
```

AppImages can be built on x86-64 or AArch64 Linux. Qt and OpenCV are bundled;
Tesseract, PDF tools, and LaTeX stay on the host. Each builder writes a SHA256
checksum beside its artifact in `dist/`.

If FUSE is unavailable, run with `--appimage-extract-and-run`. Compatibility with
older distributions than the build host requires separate testing. See the
[packaging guide](packaging/README.md) for build options and runtime dependencies.

## Enable OCR and formula previews

For local OCR and PDF processing when using the AppImage or a source install:

```sh
sudo apt install tesseract-ocr tesseract-ocr-eng poppler-utils
```

Add the language data you need, for example `tesseract-ocr-rus` or
`tesseract-ocr-deu`. Use `eng+rus` for a mixed English/Russian document.

For live LaTeX previews and typesetting Latin/Cyrillic documents with tables:

```sh
sudo apt install texlive-latex-base texlive-latex-recommended texlive-latex-extra \
  texlive-fonts-recommended texlive-lang-cyrillic cm-super-minimal
```

Formula previews use `pdflatex` and `pdftoppm`. LaTeX source editing and export
remain available without a TeX installation. Scanning uses `sane-utils` and,
for AirScan discovery, `sane-airscan`; DjVu uses `djvulibre-bin`; PDF/A uses
`ocrmypdf`. Spelling checks use Enchant 2 and installed dictionaries.

### FastIMR for printed equations

For inline and standalone formulas, install [FastIMR 0.7.0](https://github.com/andrei-b/fastimr/tree/v0.7.0)
in the local math OCR environment.

```sh
math_env="${XDG_DATA_HOME:-$HOME/.local/share}/yagf2/math-ocr/venv"
test -x "$math_env/bin/python" || python3 -m venv "$math_env"
"$math_env/bin/python" -m pip install --upgrade \
  "https://github.com/andrei-b/fastimr/archive/refs/tags/v0.7.0.zip"
```

Version 0.7.0 includes the shared print classifier and
[book profiles](docs/benchmarks/book-glyphs.md#reviewed-formula-profiles).
Each profile can learn script proportions and fit two small layers
from a book's reviewed examples. FastIMR 0.5.0 also works for basic
recognition and uses its scientific reader for longer inline expressions.

To install from a checkout next to YAGF, run the following from the
YAGF repository root after setting up the Python environment above.

```sh
"$math_env/bin/python" -m pip install --upgrade ../fastimr
"$math_env/bin/fastimr" --version
```

For a separate environment, set `YAGF_FASTIMR_PYTHON` to the absolute path
of its Python executable before launching YAGF. In **Tools → Recognition settings…**
select **Inline formulas** and **Standalone formulas** independently, then
save. Both lists include FastIMR, Rapid LaTeX OCR and configured services
that support formula recognition.

- **Original inline reader** uses the bundled script reader and local formula
  OCR. It works without FastIMR.
- **FastIMR 0.7.0 · Inline** reads expressions such as arrows and products
  and uses a separate reader for short scripts. YAGF checks script
  suggestions against other text in the book. It also accepts high-confidence
  short calls and variable lists such as `F(x)` and `Y,Z,V` on wider crops.
  Local Rapid LaTeX OCR can retry unresolved crops and preserve mathematical
  alphabets such as Fraktur when both readers agree on the characters in
  these calls and lists. Spelling checks skip that retry.
  For uncertain scripts, the book dictionary can confirm a candidate using
  one reviewed example or two independent matches on other pages. These
  corrections do not train the dictionary.
- **FastIMR 0.7.0 · Full formulas** checks the layout for multiple lines,
  fractions and matrices first. The expression reader handles arrows,
  blackboard-bold letters and indexed operators. Scientific and ordinary
  line readers handle the remaining equations. Unresolved crops with ink
  can retry locally with Rapid LaTeX OCR if installed in the same environment.

With the updated FastIMR checkout, the inline spelling pass can recheck
isolated `@`, `§`, `$`, `£` and `€` against the scan. It excludes likely
prices, email addresses, section references and edited words. A replacement
needs a confident reading of the individual glyph. The page detector also
looks for the printed strokes of membership signs and right arrows when
text OCR splits an expression or misses part of it.

Inline FastIMR can supply a second confidence estimate for review. The
verification queue and word tooltip use that estimate while the original
reading is intact. Recognition decisions still use the decoder score.
Older readers continue to work with their original scores. To use a model
trained on your own checked readings, set `YAGF_FASTIMR_CONFIDENCE_MODEL`
to the absolute path of the calibration JSON before starting YAGF. See
`training/calibrate_confidence.py` in the FastIMR checkout.

For small inline crops on an unmodified PDF or DjVu page, YAGF can render
the source again at twice the page resolution. It retains the page coordinates
and masks. The extra view is optional and limited to 24 million pixels per
page. A higher rendering resolution cannot restore details missing from a scan.
With a FastIMR build that provides `InlineVerifier.recover`, the inline path
also checks raised marks, accents and stacked indices before local fallback.

During batch recognition the [visual model](docs/benchmarks/book-glyphs.md)
keeps samples of the book's typeface from reviewed words and confident
readings. It checks printed indices first, then shrinks full-size letters
to the height of the unknown mark. Clear matches on two other pages can restore missing
script formatting when the characters already agree with the reader.
For confusions such as `T(x)` versus `T(z)` or `L` versus `Z`, the visual
model offers a review suggestion and keeps the original text. The model
uses a fixed set of examples during the second pass so that suggestions
cannot reinforce themselves.

To teach the book model a recurring symbol, correct and mark it reviewed,
then include that page in batch recognition with the other pages of the book.
Keep the page dimensions and cropping consistent. A close match to one
reviewed example on a different page can prompt a suggestion for an index
or a letter's case. Samples stay in memory while the document is open.

The FastIMR inline reader can also verify whole expressions, including
Greek letters, lists and nested scripts, with its shared print model. YAGF
checks clipped strokes against the page and can retry a difficult span
using the higher-resolution source rendering. The original crop coordinates
stay unchanged.

For recurring misreadings such as a printed `α` read as `a`, build a
[local profile](docs/benchmarks/book-glyphs.md#reviewed-formula-profiles)
from reviewed project crops, native DjVu regions or indexed JP2 pages. This optional reader
selects a profile by source fingerprint and excludes examples from the
page being recognized. To make profiles available to your desktop
launcher, put the private profile JSON files in
`${XDG_DATA_HOME:-$HOME/.local/share}/yagf2/fastimr-books/`.

The bundled paired reader also uses `inline-detail.onnx` to check small
letters at two ink thresholds. A script correction must already be among
the reader's candidates and agree with the printed position.

FastIMR 0.7.0 can retry long chains with missing operators and check
uncertain terms in nested displays using a model trained on whole formulas.
Its glyph classifier checks Fraktur, blackboard bold and calligraphic
letters, short operators and dotted exponents. Earlier wheels still work
without this classifier.
When the optional FastIMR spatial weights and tokenizer are already installed,
YAGF can check up to three uncertain inline readings per helper call after
local fallback. A 2D result must agree with a complete candidate. The model
loads on demand and can add several seconds. Set
`YAGF_FASTIMR_SPATIAL_RETRY=0` to skip this step. No model is
downloaded during recognition.

For a Jetson setup, choose a local inline model and your Jetson formula
service for standalone equations. Selecting a remote inline service also sends
suspected formulas in prose to that service during spelling checks.

Use one **Math** block per equation, bracketed matrix or system. Review
all results against the image. Accuracy on scanned books remains limited.
See the [guide](docs/user-guide.md#read-printed-equations-with-fastimr)
for opt-in correction storage.

## First document

1. **Open** an image, PDF, DjVu file, or JP2 ZIP. For an unpacked book, choose
   **File → Open JP2 folder…**. You can also **Scan** a page or paste an image
   with **Ctrl+Shift+V**. When you open more images, choose **Add to Project**
   to append them or **Open as New Project** to work on them separately.
2. Open **Tools → Recognition settings…**. Select the text model and language,
   then choose a formula model independently. **Refresh models** checks configured
   hosts and service URLs. Selections take effect when you save.
3. Use **Smart split** or **Tools → Page & layout → AI page areas…** to inspect
   the page regions. Set a block's type and language where needed.
4. Click **Recognize** for the page or selected blocks. Its dropdown includes
   whole-document recognition and **Math only** mode.
5. Select text or a source block to correct it. Use **Edit formula…** for LaTeX
   and **Navigate** to jump between formulas, problem blocks, and uncertain words across pages.
6. **Save** the project, then use **File → Export** for the desired output.

**PgUp / PgDown** navigate document pages, including while the editor has focus.
**Ctrl+Shift+J** opens the document navigator. **F4 / Shift+F4** move to the next or previous result in the active view. Use **Edit → Undo/Redo**
to reverse or restore edits.

Tools are grouped into **Recognition**, **Page & layout**, **Review**, and
**Training & experiments**. **Recognition settings…** stays directly under Tools.

## Remote models and training

The desktop works with local Tesseract. Optional HTTP services provide additional
text, formula, layout, and training capabilities on a configured inference host,
including a Jetson. Model weights and Python runtimes are installed separately;
the desktop package does not download models or enable services automatically.

- [Model discovery, separate text/formula selection, and SSH tunnels](service/OCR_DISCOVERY.md)
- [Remote OCR and page-layout services](service/README.md)
- [Native OCR training and adaptation](service/NATIVE_TRAINING.md)
- [Symbol training service](service/SYMBOL_TRAINING.md)
- [OCR experiments and benchmark CLI](docs/experiments.md)

### Recognition evidence and decisions

When local Tesseract supplies character boxes, YAGF detects inline subscripts and superscripts and rereads the small symbols separately. It also honors positions supplied by the experimental Tesseract build. Select a recognized word and click a raised or lowered character in the editor to highlight its box on the scan. Saving the project preserves the placement. Layout HTML, scientific HTML, LaTeX, Word, and formatted PDF can render the recorded script positions.

A command-line tool can reread marked subscripts with two English Tesseract models and suggest corrections for review. [Usage and results on book scans](docs/benchmarks/tesseract-subscript-rereading.md)

Every recognition attempt is retained in the project: engine and model identity, reported version/hash, exact input PNG, source-file and preprocessing SHA-256 fingerprints, original coordinate mappings, full structured output, elapsed time, errors and warnings. Tesseract also records its version, traineddata fingerprints and original TSV. Remote retries retain their individual responses and crop coordinates. Shared input images and coordinate frames are stored once per page.

Open **Review OCR readings → Recognition history…** to inspect a run and its crop, output, preprocessing, coordinate frames and decisions. Accepting a companion or specialist reading records an acceptance; **Reject this reading** or keeping a specialist's original text records a rejection. Review choices apply when you save the review window and support Undo/Redo.

Rerunning OCR, recognizing selected blocks and changing preprocessing retain earlier evidence. Failed and cancelled attempts are retained without replacing the current text. Unknown model versions, hashes and original-image mappings remain explicitly unknown; YAGF cannot recover processing steps that a remote service does not report. Older projects remain readable. History increases project size; oversized or invalid history produces a save error instead of being silently removed.

## Build and test from source

Enable the public-file commit audit once per clone:

```sh
./packaging/install-git-hooks.sh
```

The audit runs before commits, merge commits and `git am`. It reads the staged
Git snapshot and rejects detected private configuration, keys, deployment paths
and concrete service addresses. Real deployment settings belong in private local
configuration. You can check staged content manually with
`python3 packaging/check-public-files.py --staged`.

On Ubuntu, `packaging/install-build-deps-ubuntu.sh` installs the compiler, CMake,
Ninja, Qt 6 development packages, OpenCV, OpenJPEG, libzip, and packaging tools. Use `--print` to
inspect the package list first.

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --parallel 4
ctest --test-dir build --output-on-failure
./build/yagf2 /path/to/book.pdf
```

For a user-local install:

```sh
cmake --install build --prefix "$HOME/.local"
```

To open `*.yagf.json` projects in YAGF by default, refresh the desktop
databases and set the handler for the YAGF project type.

```sh
update-mime-database "$HOME/.local/share/mime"
update-desktop-database "$HOME/.local/share/applications"
xdg-mime default io.github.andrei_b.YAGF.desktop application/x-yagf-project
```

Ensure `~/.local/bin` is on your desktop session's PATH. Build requirements are
CMake 3.21+, a C++23 compiler, Qt 6.2+, OpenCV 4.4+ with core, imgproc,
features2d, and calib3d, and pkg-config with OpenJPEG 2.4+ and libzip
(`libopenjp2-7-dev` and `libzip-dev` on Ubuntu). Build `.deb` and AppImage artifacts with the scripts in
[packaging](packaging/README.md); additional CMake arguments are supported.

## Documentation and license

- [User guide](docs/user-guide.md): detailed recognition, correction, layout,
  export, and training workflows.
- [Packaging guide](packaging/README.md): Ubuntu packages, AppImages, and optional
  runtime tools.
- [Architecture](ARCHITECTURE.md): source layout and component boundaries.
- [Authors](AUTHORS) and [GPL-3.0-or-later license](COPYING).

The historical Qt 4 application is preserved on the
[`legacy` branch](https://github.com/andrei-b/YAGF/tree/legacy).
