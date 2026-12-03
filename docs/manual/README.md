# gtopt User Manual

The gtopt User Manual is a single PDF assembled from the Markdown guides
in `docs/`.  The guides stay the single source: this directory holds only
the chapter layout, short chapter introductions and the build script.
The Markdown entry point, with every chapter linked to its guides, is
[index.md](index.md).

| File | Purpose |
|------|---------|
| `manual.toml` | Chapters and the guides (or guide sections) each one includes |
| `chapters/*.md` | One-paragraph introduction of each chapter |
| `build_manual.py` | Assembles the guides with pandoc and typesets them with tectonic |
| `preamble.tex` | Fonts, page style and code-block settings added to pandoc's LaTeX template |
| `index.md` | Generated Markdown entry point (`build_manual.py --index`) |

## Building

Requirements: Python >= 3.11, [pandoc](https://pandoc.org) >= 3.1 (CI
pins 3.6.4), [tectonic](https://tectonic-typesetting.github.io) (CI pins
0.15.0, as for the white paper) and, only when a guide includes an SVG
image, `cairosvg` (`pip install cairosvg`).

```bash
python docs/manual/build_manual.py              # docs/manual/build/gtopt-manual.pdf
python docs/manual/build_manual.py --tex-only   # LaTeX only (no tectonic)
python docs/manual/build_manual.py --index      # regenerate index.md
python docs/manual/build_manual.py --check      # index.md current + public-text lint
```

`$PANDOC` and `$TECTONIC` override the binaries found on `PATH`.  The
first tectonic run downloads the LaTeX packages it needs and caches them.
The GitHub workflow `docs.yml` (job `build-manual`, run by hand) builds
the PDF and uploads it as the `user-manual-pdf` artifact.

## How a guide becomes a chapter

- Each `parts` entry of `manual.toml` names a guide, or one section of a
  guide by its GitHub heading anchor (`docs/scripts-guide.md#run_gtopt`),
  optionally with a `title` and `exclude` anchors.  "Table of Contents"
  sections are dropped.
- Headings are shifted under the chapter; the guide's own section
  numbers are kept in the titles, so "§3.2" references in the text still
  match.
- Links between included guides become links inside the PDF; links to
  other files, and to anchors of sections that are not included, point
  at the repository on GitHub.
- Wide tables get proportional column widths so that cells wrap, code
  blocks wrap long lines, and symbols the text font lacks are typeset
  with DejaVu Sans; emoji are dropped.
- The mathematical formulation is not included: it is linked
  (Appendix B), so that it is read in its current version.

To add a guide, add it to `manual.toml`, run `--index`, and build.  A
guide that is still being written can be listed with `optional = true`:
the build then puts a placeholder paragraph in its place.

## Public text

The repository is public.  `--check` (and every build) reports, in the
included guides, internal host names, home-directory paths, private
repository names, issue numbers of the development tracker and internal
notes.  Commercial-solver timings and non-public study results must also
stay out of the guides; the lint cannot detect them, so review new text
for them by hand.
