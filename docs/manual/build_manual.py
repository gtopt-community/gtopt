#!/usr/bin/env python3
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Build the gtopt User Manual from the Markdown guides.

The manual is assembled at build time from the guides listed in
``docs/manual/manual.toml``; no guide text is copied into this
directory.  Pipeline:

1. every source guide is parsed once by pandoc (GitHub-flavoured
   Markdown) into its JSON AST;
2. the configured sections are selected, headings are shifted under the
   chapter, heading ids get a per-guide prefix, links between included
   guides become links inside the document and every other relative link
   points at the repository on GitHub;
3. pandoc writes one LaTeX document (``build/gtopt-manual.tex``) and
   tectonic, the white-paper toolchain, typesets it.

Usage::

    python docs/manual/build_manual.py            # LaTeX + PDF
    python docs/manual/build_manual.py --tex-only # LaTeX only
    python docs/manual/build_manual.py --index    # rewrite index.md
    python docs/manual/build_manual.py --check    # index.md current, lint

Requires pandoc >= 3.1 and tectonic (CI pins 0.15.0) on ``PATH`` (or
``$PANDOC`` / ``$TECTONIC``), and Python >= 3.11 (tomllib).  SVG
images need ``cairosvg`` (pip).
"""

from __future__ import annotations

import argparse
import copy
import functools
import hashlib
import json
import os
import posixpath
import re
import shutil
import subprocess
import sys
import tomllib
from dataclasses import dataclass, field
from pathlib import Path
from typing import Any

HERE = Path(__file__).resolve().parent
REPO = HERE.parent.parent
CONFIG = HERE / "manual.toml"
INDEX = HERE / "index.md"
BUILD = HERE / "build"
PREAMBLE = HERE / "preamble.tex"

READER = "gfm+tex_math_dollars+tex_math_gfm+footnotes+alerts"

# Text that must never reach a public page (see docs/manual/README.md).
PUBLIC_LINT = [
    (re.compile(r"/home/[a-z_]+"), "home-directory path"),
    (re.compile(r"(?<![\w&/:])#\d{3,4}(?![\w-])"), "issue number"),
    (re.compile(r"feedback memory", re.IGNORECASE), "internal note"),
]

# Internal host and private repository names, stored as SHA-256 prefixes
# so this public script does not spell them out.  Every lower-cased word
# token (letters, digits, '-') whose digest is listed is reported.
PRIVATE_DIGESTS = {
    "3565408c3238f9d6": "internal host name",
    "d20a8eeb7e6db017": "internal host name",
    "6057a3e7a5c8d223": "internal host name",
    "d7cb8938ee570007": "internal host name",
    "645e3597571c5c8b": "internal host name",
    "8b5f00c9dd7de738": "internal host name",
    "4dbdc5897932624b": "internal host name",
    "85341614338367c6": "private repository name",
    "55eb9368c7a8c36b": "private repository name",
    "afac710955183b35": "private repository name",
    "f299daf7fecbe7a6": "private repository name",
    "c210531943226fb5": "private repository name",
}
WORD_TOKEN = re.compile(r"[a-z0-9]+(?:-[a-z0-9]+)*")


def private_names(line: str) -> list[str]:
    """Kinds of the private names that occur in *line*."""
    kinds = []
    for tok in WORD_TOKEN.findall(line.lower()):
        kind = PRIVATE_DIGESTS.get(hashlib.sha256(tok.encode()).hexdigest()[:16])
        if kind:
            kinds.append(kind)
    return kinds


TOC_TITLES = {"table of contents", "contents", "índice"}


# --------------------------------------------------------------------------
# configuration


@dataclass
class Part:
    """One included guide or guide section."""

    src: str  # repo-relative path
    anchor: str | None = None
    title: str | None = None
    exclude: list[str] = field(default_factory=list)
    optional: bool = False  # a guide still being written: placeholder


@dataclass
class Chapter:
    """A chapter (or appendix) of the manual."""

    title: str
    intro: str | None
    parts: list[Part]
    appendix: bool = False


def _part(entry: str | dict[str, Any]) -> Part:
    if isinstance(entry, str):
        entry = {"src": entry}
    src = entry["src"]
    anchor = None
    if "#" in src:
        src, anchor = src.split("#", 1)
    return Part(
        src=src,
        anchor=anchor,
        title=entry.get("title"),
        exclude=list(entry.get("exclude", [])),
        optional=bool(entry.get("optional", False)),
    )


def load_config(path: Path = CONFIG) -> tuple[dict[str, Any], list[Chapter]]:
    """Read ``manual.toml``: the manual metadata and its chapters."""
    with path.open("rb") as fh:
        cfg = tomllib.load(fh)
    chapters = []
    for key, appendix in (("chapter", False), ("appendix", True)):
        for ch in cfg.get(key, []):
            chapters.append(
                Chapter(
                    title=ch["title"],
                    intro=ch.get("intro"),
                    parts=[_part(p) for p in ch.get("parts", [])],
                    appendix=appendix,
                )
            )
    return cfg["manual"], chapters


# --------------------------------------------------------------------------
# pandoc AST helpers


def pandoc_exe() -> str:
    """The pandoc binary (``$PANDOC`` or ``PATH``)."""
    exe = os.environ.get("PANDOC") or shutil.which("pandoc")
    if not exe:
        sys.exit("pandoc not found (install pandoc >= 3.1 or set $PANDOC)")
    return exe


_AST_CACHE: dict[str, dict[str, Any]] = {}


def read_ast(rel: str) -> dict[str, Any]:
    """The pandoc JSON AST of a repo-relative Markdown file (cached)."""
    if rel not in _AST_CACHE:
        path = REPO / rel
        if not path.is_file():
            sys.exit(f"manual.toml: {rel} does not exist")
        out = subprocess.run(
            [pandoc_exe(), "-f", READER, "-t", "json", str(path)],
            check=True,
            capture_output=True,
            text=True,
        ).stdout
        _AST_CACHE[rel] = json.loads(out)
    return copy.deepcopy(_AST_CACHE[rel])


def stringify(node: Any) -> str:
    """Plain text of an AST fragment."""
    if isinstance(node, list):
        return "".join(stringify(n) for n in node)
    if not isinstance(node, dict):
        return ""
    t = node.get("t")
    c = node.get("c")
    if t == "Str":
        return c
    if t in ("Space", "SoftBreak", "LineBreak"):
        return " "
    if t in ("Code", "Math"):
        return c[1]
    if t in ("Link", "Image"):
        return stringify(c[1])
    if isinstance(c, list):
        return stringify(c)
    return ""


def is_header(block: dict[str, Any]) -> bool:
    return block.get("t") == "Header"


def header_level(block: dict[str, Any]) -> int:
    return int(block["c"][0])


def header_id(block: dict[str, Any]) -> str:
    return str(block["c"][1][0])


def section_end(blocks: list[dict[str, Any]], start: int) -> int:
    """Index after the section whose header is ``blocks[start]``."""
    level = header_level(blocks[start])
    for i in range(start + 1, len(blocks)):
        if is_header(blocks[i]) and header_level(blocks[i]) <= level:
            return i
    return len(blocks)


def select_blocks(part: Part) -> list[dict[str, Any]]:
    """The blocks of ``part``: anchor section, minus excludes and TOCs."""
    if part.optional and not (REPO / part.src).is_file():
        print(f"note: {part.src} not written yet: placeholder", file=sys.stderr)
        return [
            {
                "t": "Para",
                "c": text_inlines(
                    f"This section is generated from {part.src}, "
                    "which is not part of this build yet."
                ),
            }
        ]
    blocks = read_ast(part.src)["blocks"]
    if part.anchor:
        for i, b in enumerate(blocks):
            if is_header(b) and header_id(b) == part.anchor:
                blocks = blocks[i : section_end(blocks, i)]
                break
        else:
            sys.exit(f"manual.toml: no heading #{part.anchor} in {part.src}")
    drop = set(part.exclude)
    out: list[dict[str, Any]] = []
    i = 0
    found: set[str] = set()
    while i < len(blocks):
        b = blocks[i]
        if is_header(b) and (
            header_id(b) in drop or stringify(b["c"][2]).strip().lower() in TOC_TITLES
        ):
            found.add(header_id(b))
            i = section_end(blocks, i)
            continue
        out.append(b)
        i += 1
    missing = drop - found
    if missing:
        sys.exit(
            f"manual.toml: {part.src}: excluded anchors not found: {sorted(missing)}"
        )
    return out


def walk(node: Any, fn) -> Any:
    """Apply ``fn`` bottom-up; ``fn`` returns a node, a list or None."""
    if isinstance(node, list):
        out = []
        for n in node:
            r = walk(n, fn)
            if isinstance(r, list) and isinstance(n, dict):
                out.extend(r)
            else:
                out.append(r)
        return out
    if isinstance(node, dict):
        if "c" in node:
            node = dict(node)
            node["c"] = walk(node["c"], fn)
        if "t" in node:
            r = fn(node)
            if r is not None:
                return r
        return node
    return node


def raw_inline(tex: str) -> dict[str, Any]:
    return {"t": "RawInline", "c": ["latex", tex]}


def raw_block(tex: str) -> dict[str, Any]:
    return {"t": "RawBlock", "c": ["latex", tex]}


def text_inlines(text: str) -> list[dict[str, Any]]:
    out: list[dict[str, Any]] = []
    for i, w in enumerate(text.split(" ")):
        if i:
            out.append({"t": "Space"})
        if w:
            out.append({"t": "Str", "c": w})
    return out


_TEX_ESC = {
    "\\": r"\textbackslash{}",
    "{": r"\{",
    "}": r"\}",
    "$": r"\$",
    "&": r"\&",
    "#": r"\#",
    "^": r"\textasciicircum{}",
    "_": r"\_",
    "%": r"\%",
    "~": r"\textasciitilde{}",
}
_BREAK_AFTER = set("_./-,=:|")


def code_tex(text: str) -> str:
    """Inline code as ``\\texttt`` with break points after separators."""
    parts = []
    for ch in clean_chars(text):
        if ch in SYMBOL_CHARS:
            parts.append("{\\symbolfont " + ch + "}")
            continue
        parts.append(_TEX_ESC.get(ch, ch))
        if ch in _BREAK_AFTER:
            parts.append(r"\allowbreak{}")
    return r"\texttt{" + "".join(parts) + "}"


# Characters the text fonts lack: typeset with DejaVu Sans (\\symbolfont)
# or replaced (emoji have no glyph in any bundled font).
SYMBOL_CHARS = set("✓✗✱☐☑⌈⌉⌊⌋⟶⟵⚠ℓ→←↔⇒")
REPLACE_CHARS = {"✅": "✓", "❌": "✗", "✔": "✓", "✖": "✗", "\ufe0f": ""}
EMOJI = re.compile("[\U0001f000-\U0001faff\u23f0-\u23ff\u2600-\u2603]")


def clean_chars(text: str, mono: bool = False) -> str:
    """Map emoji to plain symbols; in code drop what no mono font has."""
    for k, v in REPLACE_CHARS.items():
        text = text.replace(k, v)
    text = EMOJI.sub("", text)
    if mono:
        text = text.replace("ℓ", "l")
    return text


def str_inlines(text: str) -> Any:
    """A Str node, split so that symbol characters use \\symbolfont."""
    text = clean_chars(text)
    if not any(ch in SYMBOL_CHARS or ch == "|" for ch in text):
        return {"t": "Str", "c": text}
    out: list[dict[str, Any]] = []
    buf = ""
    for ch in text:
        if ch in SYMBOL_CHARS or ch == "|":
            if buf:
                out.append({"t": "Str", "c": buf})
                buf = ""
            if ch == "|":
                out.append(raw_inline("\\textbar\\allowbreak{}"))
            else:
                out.append(raw_inline("{\\symbolfont " + ch + "}"))
        else:
            buf += ch
    if buf:
        out.append({"t": "Str", "c": buf})
    return out


LINE_CHARS = 100  # characters of \\small text per line, roughly


def _cell_text_len(cell: list[Any]) -> int:
    return len(stringify(cell[4]).strip())


def size_table(table: dict[str, Any]) -> None:
    """Give a wide table relative column widths, so cells wrap.

    pandoc keeps ``l`` columns (no wrapping) when the Markdown source
    lines of a pipe table are short; long cell text then runs off the
    page.  Short columns keep their natural width; the rest of the line
    is shared by the long ones.
    """
    _, _, colspecs, head, bodies, foot = table["c"]
    n = len(colspecs)
    rows = list(head[1]) + list(foot[1])
    for body in bodies:
        rows += list(body[2]) + list(body[3])
    longest = [0] * n
    for row in rows:
        col = 0
        for cell in row[1]:
            if col < n:
                longest[col] = max(longest[col], _cell_text_len(cell))
            col += int(cell[3])
    if sum(longest) + 3 * n <= LINE_CHARS:
        return
    short = [L + 3 <= 18 for L in longest]
    fixed = sum((L + 3) / LINE_CHARS for L, s in zip(longest, short) if s)
    weights = [max(L, 8) ** 0.7 if not s else 0.0 for L, s in zip(longest, short)]
    free = max(0.98 - fixed, 0.3)
    total = sum(weights) or 1.0
    widths = [
        (longest[i] + 3) / LINE_CHARS if short[i] else free * weights[i] / total
        for i in range(n)
    ]
    scale = min(1.0, 0.98 / sum(widths))
    for spec, w in zip(colspecs, widths):
        spec[1] = {"t": "ColWidth", "c": round(w * scale, 4)}


TEXT_ARG = re.compile(r"\\text\{[^{}$]*\}")


def fix_math(tex: str) -> str:
    """MathJax accepts ``x_\\min`` and a bare ``_`` in ``\\text{}``; LaTeX
    needs ``x_{\\min}`` and ``\\_``."""
    tex = TEXT_ARG.sub(lambda m: re.sub(r"(?<!\\)_", r"\\_", m[0]), tex)
    return re.sub(r"([_^])\s*(\\[A-Za-z]+)", r"\1{\2}", tex)


# --------------------------------------------------------------------------
# assembling


@functools.cache
def file_anchors(rel: str) -> frozenset[str]:
    """Every heading id and HTML anchor of a Markdown file."""
    found: set[str] = set()

    def visit(node: dict[str, Any]) -> None:
        if node.get("t") == "Header":
            found.add(header_id(node))
        elif node.get("t") in ("RawInline", "RawBlock") and node["c"][0] == "html":
            found.update(re.findall(r'<a\s+(?:id|name)="([^"]+)"', node["c"][1]))

    walk(read_ast(rel)["blocks"], visit)
    return frozenset(found)


def file_prefix(rel: str) -> str:
    """Heading-id prefix of a guide: ``docs/scripts/x.md`` -> ``scripts-x``."""
    p = rel.removesuffix(".md")
    p = p.removeprefix("docs/")
    return re.sub(r"[^A-Za-z0-9]+", "-", p).strip("-").lower()


class Assembler:
    """Turns the configured parts into one pandoc document."""

    def __init__(self, meta: dict[str, Any], chapters: list[Chapter]):
        self.meta = meta
        self.chapters = chapters
        self.ids: set[str] = set()
        self.file_top: dict[str, str] = {}  # file -> first heading id
        self.warnings: list[str] = []
        self.images: dict[str, str] = {}  # build-relative name -> source
        self.repo_url = meta["repo_url"].rstrip("/")
        self.repo_ref = meta.get("repo_ref", "master")

    # -- ids ---------------------------------------------------------------

    def _collect(self, rel: str, blocks: list[dict[str, Any]]) -> None:
        pre = file_prefix(rel)
        for b in blocks:
            if is_header(b):
                hid = f"{pre}--{header_id(b)}"
                self.ids.add(hid)
                self.file_top.setdefault(rel, hid)

        def anchors(node: dict[str, Any]) -> None:
            if node.get("t") == "RawInline" and node["c"][0] == "html":
                m = re.match(r'<a\s+(?:id|name)="([^"]+)"', node["c"][1])
                if m:
                    self.ids.add(f"{pre}--{m.group(1)}")

        walk(blocks, anchors)

    # -- links -------------------------------------------------------------

    def _github(self, rel: str, anchor: str | None) -> str:
        kind = "tree" if (REPO / rel).is_dir() else "blob"
        url = f"{self.repo_url}/{kind}/{self.repo_ref}/{rel}"
        return url + (f"#{anchor}" if anchor else "")

    def _resolve(self, src_rel: str, url: str) -> str | None:
        """New target for a link in ``src_rel`` (None: drop the link)."""
        if re.match(r"^[a-z][a-z0-9+.-]*:", url, re.IGNORECASE):
            return url
        path, _, anchor = url.partition("#")
        if not path:
            target = src_rel
        else:
            base = posixpath.dirname(src_rel)
            target = posixpath.normpath(posixpath.join(base, path))
            if target.startswith(".."):
                self.warnings.append(f"{src_rel}: link outside the repo: {url}")
                return None
        if target.endswith(".md"):
            if anchor:
                hid = f"{file_prefix(target)}--{anchor}"
                if hid in self.ids:
                    return "#" + hid
            elif target in self.file_top:
                return "#" + self.file_top[target]
        if not (REPO / target).exists():
            self.warnings.append(f"{src_rel}: broken link: {url}")
            return None
        if anchor and target.endswith(".md") and anchor not in file_anchors(target):
            self.warnings.append(f"{src_rel}: broken anchor: {url}")
        return self._github(target, anchor or None)

    # -- images ------------------------------------------------------------

    def _image(self, src_rel: str, node: dict[str, Any]) -> Any:
        url = node["c"][2][0]
        alt = stringify(node["c"][1]) or posixpath.basename(url)
        if re.match(r"^[a-z]+:", url, re.IGNORECASE):
            # remote images (badges): not fetched at build time
            return {"t": "Emph", "c": text_inlines(f"[{alt}]")}
        target = posixpath.normpath(
            posixpath.join(posixpath.dirname(src_rel), url.split("#")[0])
        )
        if not (REPO / target).is_file():
            self.warnings.append(f"{src_rel}: missing image: {url}")
            return {"t": "Emph", "c": text_inlines(f"[missing image: {alt}]")}
        name = "img/" + re.sub(r"[^A-Za-z0-9.]+", "-", target)
        if name.endswith(".svg"):
            name = name[:-4] + ".pdf"
        self.images[name] = target
        node = copy.deepcopy(node)
        node["c"][2][0] = name
        return node

    # -- per-part transform ------------------------------------------------

    def _transform(
        self, rel: str, blocks: list[dict[str, Any]], title: str | None
    ) -> list[dict[str, Any]]:
        def size(node: dict[str, Any]) -> None:
            if node.get("t") == "Table":
                size_table(node)

        blocks = walk(blocks, size)
        pre = file_prefix(rel)
        levels = [header_level(b) for b in blocks if is_header(b)]
        top = min(levels) if levels else 1
        first_header = next((i for i, b in enumerate(blocks) if is_header(b)), None)
        out: list[dict[str, Any]] = []
        retitle = None
        if title:
            single_top = (
                levels.count(top) == 1
                and first_header is not None
                and (header_level(blocks[first_header]) == top)
            )
            if single_top:
                retitle = first_header
                shift = 2 - top
            else:
                # several top-level sections: put them under a new heading
                hid = f"{pre}--manual-part"
                self.file_top.setdefault(rel, hid)
                out.append(
                    {"t": "Header", "c": [2, [hid, [], []], text_inlines(title)]}
                )
                shift = 3 - top
        else:
            shift = 2 - top

        def fix_inline(node: dict[str, Any]) -> Any:
            t = node["t"]
            if t == "Link":
                new = self._resolve(rel, node["c"][2][0])
                if new is None:
                    return {"t": "Span", "c": [["", [], []], node["c"][1]]}
                node["c"][2][0] = new
                return node
            if t == "Str":
                return str_inlines(node["c"])
            if t == "Image":
                return self._image(rel, node)
            if t == "Math":
                node["c"][1] = fix_math(node["c"][1])
                return node
            if t == "RawInline" and node["c"][0] == "html":
                m = re.match(r'<a\s+(?:id|name)="([^"]+)"', node["c"][1])
                if m:
                    return raw_inline(
                        r"\phantomsection\label{" + f"{pre}--{m.group(1)}" + "}"
                    )
                if re.match(r"<br\s*/?>", node["c"][1], re.IGNORECASE):
                    return {"t": "LineBreak"}
            return None

        def fix_body(node: dict[str, Any]) -> Any:
            r = fix_inline(node)
            if r is not None:
                return r
            t = node["t"]
            if t == "Code":
                return raw_inline(code_tex(node["c"][1]))
            if t == "CodeBlock":
                text = clean_chars(node["c"][1], mono=True).replace(
                    r"\end{Verbatim}", r"\end {Verbatim}"
                )
                return raw_block(
                    "\\begin{Verbatim}[breaklines,breakanywhere,"
                    "fontsize=\\small]\n" + text + "\n\\end{Verbatim}"
                )
            return None

        for i, b in enumerate(blocks):
            if is_header(b):
                level, (hid, cls, kv), inl = b["c"]
                inl = walk(inl, fix_inline)
                if i == retitle and title:
                    inl = text_inlines(title)
                new_level = min(max(level + shift, 2), 6)
                out.append(
                    {"t": "Header", "c": [new_level, [f"{pre}--{hid}", cls, kv], inl]}
                )
            else:
                out.append(walk(b, fix_body))
        return out

    # -- document ----------------------------------------------------------

    def intro_blocks(self, rel: str) -> list[dict[str, Any]]:
        blocks = read_ast(rel)["blocks"]
        # drop the intro's own title; the chapter heading replaces it
        if blocks and is_header(blocks[0]) and header_level(blocks[0]) == 1:
            blocks = blocks[1:]
        return self._transform(rel, blocks, None)

    def build(self) -> dict[str, Any]:
        selected: list[tuple[Chapter, list[tuple[Part, list[dict[str, Any]]]]]] = []
        for ch in self.chapters:
            parts = []
            for p in ch.parts:
                blocks = select_blocks(p)
                self._collect(p.src, blocks)
                parts.append((p, blocks))
            selected.append((ch, parts))

        doc_blocks: list[dict[str, Any]] = []
        in_appendix = False
        for n, (ch, parts) in enumerate(selected, 1):
            if ch.appendix and not in_appendix:
                doc_blocks.append(raw_block(r"\appendix"))
                in_appendix = True
            doc_blocks.append(
                {
                    "t": "Header",
                    "c": [1, [f"chapter-{n}", [], []], text_inlines(ch.title)],
                }
            )
            if ch.intro:
                doc_blocks += self.intro_blocks(ch.intro)
            for p, blocks in parts:
                doc_blocks += self._transform(p.src, blocks, p.title)
        ast = read_ast(self.chapters[0].parts[0].src)
        ast["meta"] = {}
        ast["blocks"] = doc_blocks
        return ast


# --------------------------------------------------------------------------
# outputs


def git_describe() -> str:
    try:
        return subprocess.run(
            ["git", "-C", str(REPO), "rev-parse", "--short=10", "HEAD"],
            check=True,
            capture_output=True,
            text=True,
        ).stdout.strip()
    except (OSError, subprocess.CalledProcessError):
        return ""


def convert_images(asm: Assembler, out: Path) -> None:
    for name, src in asm.images.items():
        dst = out / name
        dst.parent.mkdir(parents=True, exist_ok=True)
        if src.endswith(".svg"):
            import cairosvg  # pylint: disable=import-outside-toplevel

            cairosvg.svg2pdf(url=str(REPO / src), write_to=str(dst))
        else:
            shutil.copyfile(REPO / src, dst)


def write_tex(meta: dict[str, Any], chapters: list[Chapter], out: Path) -> Path:
    asm = Assembler(meta, chapters)
    ast = asm.build()
    out.mkdir(parents=True, exist_ok=True)
    convert_images(asm, out)
    (out / "manual.json").write_text(json.dumps(ast))
    rev = git_describe()
    tex = out / "gtopt-manual.tex"
    cmd = [
        pandoc_exe(),
        "-f",
        "json",
        "-t",
        "latex",
        "-s",
        "--top-level-division=chapter",
        "--toc",
        "--toc-depth=2",
        "--number-sections",
        "-H",
        str(PREAMBLE),
        "-M",
        f"title={meta['title']}",
        "-M",
        f"subtitle={meta.get('subtitle', '')} --- version {meta['version']}",
        "-M",
        f"author={meta['author']}",
        "-M",
        f"date=Version {meta['version']}" + (f" (git {rev})" if rev else ""),
        "-V",
        "documentclass=book",
        "-V",
        "classoption=oneside",
        "-V",
        "papersize=a4",
        "-V",
        "geometry=margin=2.2cm",
        "-V",
        "secnumdepth=1",
        "-V",
        "colorlinks=true",
        "-V",
        "linkcolor=blue!50!black",
        "-V",
        "urlcolor=blue!50!black",
        "-o",
        str(tex),
        str(out / "manual.json"),
    ]
    subprocess.run(cmd, check=True)
    for w in asm.warnings:
        print("warning:", w, file=sys.stderr)
    return tex


def run_tectonic(tex: Path) -> Path:
    exe = os.environ.get("TECTONIC") or shutil.which("tectonic")
    if not exe:
        sys.exit("tectonic not found (CI pins 0.15.0; or set $TECTONIC)")
    subprocess.run(
        [exe, "--keep-logs", "--outdir", str(tex.parent), str(tex)], check=True
    )
    return tex.with_suffix(".pdf")


def lint(chapters: list[Chapter]) -> list[str]:
    """Public-text findings in the included guides and chapter intros."""
    files = sorted(
        {p.src for ch in chapters for p in ch.parts if (REPO / p.src).is_file()}
        | {ch.intro for ch in chapters if ch.intro}
    )
    found = []
    for rel in files:
        for n, line in enumerate((REPO / rel).read_text().splitlines(), 1):
            for rx, what in PUBLIC_LINT:
                if rx.search(line):
                    found.append(f"{rel}:{n}: {what}: {line.strip()[:100]}")
            found.extend(
                f"{rel}:{n}: {what}: {line.strip()[:100]}"
                for what in dict.fromkeys(private_names(line))
            )
    return found


def render_index(meta: dict[str, Any], chapters: list[Chapter]) -> str:
    """``index.md``: the Markdown entry point, generated from the config."""
    lines = [
        f"# {meta['title']} {meta['version']}",
        "",
        "<!-- Generated by docs/manual/build_manual.py --index; do not edit. -->",
        "",
        "The manual is assembled from the guides below; read them here on",
        "GitHub or build the PDF (see [README](README.md)).  The",
        "mathematical model is in the",
        "[formulation](../formulation/mathematical-formulation.md).",
        "",
    ]
    letter = iter("ABCDEFGHIJ")
    num = 0
    for ch in chapters:
        if ch.appendix:
            label = f"Appendix {next(letter)}"
        else:
            num += 1
            label = f"Chapter {num}"
        lines.append(f"## {label}. {ch.title}")
        lines.append("")
        if ch.intro:
            lines.append(
                f"- [Introduction]({posixpath.relpath(ch.intro, 'docs/manual')})"
            )
        for p in ch.parts:
            link = posixpath.relpath(p.src, "docs/manual")
            if p.anchor:
                link += f"#{p.anchor}"
            name = p.title or (p.anchor or posixpath.basename(p.src))
            if p.optional and not (REPO / p.src).is_file():
                lines.append(f"- {name} (in preparation: `{p.src}`)")
            else:
                lines.append(f"- [{name}]({link})")
        lines.append("")
    return "\n".join(lines)


def main(argv: list[str] | None = None) -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--out", type=Path, default=BUILD, help="build directory")
    ap.add_argument("--tex-only", action="store_true", help="stop after LaTeX")
    ap.add_argument("--index", action="store_true", help="rewrite index.md")
    ap.add_argument(
        "--check",
        action="store_true",
        help="fail when index.md is stale or the public-text lint finds text",
    )
    args = ap.parse_args(argv)
    meta, chapters = load_config()

    if args.index:
        INDEX.write_text(render_index(meta, chapters))
        print(f"wrote {INDEX.relative_to(REPO)}")
        return 0
    findings = lint(chapters)
    for f in findings:
        print("public-text:", f, file=sys.stderr)
    if args.check:
        stale = not INDEX.is_file() or INDEX.read_text() != render_index(meta, chapters)
        if stale:
            print("index.md is stale: run build_manual.py --index", file=sys.stderr)
        return 1 if (stale or findings) else 0

    tex = write_tex(meta, chapters, args.out)
    print(f"wrote {tex}")
    if not args.tex_only:
        pdf = run_tectonic(tex)
        print(f"wrote {pdf}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
