# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Annex text: PDF -> per-page text (poppler ``pdftotext``), zip members.

Scanned annexes (no text layer) are read with OCR (``pdftoppm`` page
images + ``tesseract spa+eng``) when they are short; OCR text starts with
an ``[OCR]`` line, so its findings can be weighed accordingly.

Texts are cached next to the data (``txt/<unit>/<doc>[_m<k>].txt``, pages
separated by form feeds), so classification reruns cost no extraction.
Zip annexes are read in memory: only ``.pdf`` members under a size cap,
written under a name made here (never a path taken from the archive).
"""

from __future__ import annotations

import logging
import shutil
import subprocess
import zipfile
from collections.abc import Callable, Iterable
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

from gtopt_shared.atomic_write import write_bytes_atomic, write_text_atomic

logger = logging.getLogger(__name__)

PAGE_BREAK = "\f"

Runner = Callable[[list[str]], str]


OCR_MARK = "[OCR]"


ByteRunner = Callable[[list[str]], bytes]
#: Archive annexes read with libarchive's ``bsdtar`` (rar 4/5, 7z).
ARCHIVE_EXT = frozenset({".rar", ".7z"})


def run_bytes(cmd: list[str]) -> bytes:
    """Run a tool (pdftotext, pdftoppm, tesseract, bsdtar); stdout or b''."""
    exe = shutil.which(cmd[0])
    if exe is None:
        raise FileNotFoundError(
            f"{cmd[0]} not found (poppler-utils / tesseract / libarchive-tools)"
        )
    proc = subprocess.run(  # noqa: S603 - fixed tools, file paths only
        [exe, *cmd[1:]], capture_output=True, check=False
    )
    if proc.returncode != 0:
        logger.warning("%s failed: %s", cmd, proc.stderr.decode(errors="replace")[:200])
        return b""
    return proc.stdout


def run_tool(cmd: list[str]) -> str:
    """Run a text tool; stdout as text or ''."""
    return run_bytes(cmd).decode("utf-8", errors="replace")


def archive_pdf_members(
    path: Path, max_mb: float = 60.0, run: ByteRunner | None = None
) -> list[tuple[str, bytes]]:
    """``[(member name, bytes)]`` of the PDF members of a rar / 7z annex
    (``bsdtar -tf`` lists, ``bsdtar -xOf`` extracts one member to stdout;
    nothing is written outside the cache)."""
    run = run or run_bytes
    names = run(["bsdtar", "-tf", str(path)]).decode("utf-8", errors="replace")
    out: list[tuple[str, bytes]] = []
    for name in names.splitlines():
        if not name.lower().endswith(".pdf"):
            continue
        body = run(["bsdtar", "-xOf", str(path), name])
        if len(body) > max_mb * 1024 * 1024 or not body:
            logger.info("%s: skip member %s", path.name, name)
            continue
        out.append((name, body))
    return out


def zip_pdf_members(path: Path, max_mb: float = 60.0) -> list[tuple[str, bytes]]:
    """``[(member name, bytes)]`` of the PDF members of a zip annex."""
    out: list[tuple[str, bytes]] = []
    try:
        with zipfile.ZipFile(path) as zf:
            for info in zf.infolist():
                if info.is_dir() or not info.filename.lower().endswith(".pdf"):
                    continue
                if info.file_size > max_mb * 1024 * 1024:
                    logger.info("%s: skip member %s (size)", path.name, info.filename)
                    continue
                with zf.open(info) as fh:
                    out.append((info.filename, fh.read()))
    except zipfile.BadZipFile:
        logger.warning("%s: not a zip", path)
    return out


def pdf_files(path: Path, run: ByteRunner | None = None) -> list[tuple[str, Path]]:
    """``[(label, pdf path)]`` of an annex: itself, or the PDF members of a
    zip / rar / 7z (unpacked once to ``<doc>_m<k>.pdf`` beside it)."""
    ext = path.suffix.lower()
    if ext != ".zip" and ext not in ARCHIVE_EXT:
        return [(path.name, path)]
    out: list[tuple[str, Path]] = []
    done = sorted(path.parent.glob(f"{path.stem}_m*.pdf"))
    if ext in ARCHIVE_EXT and done:
        return [(f"{path.name}:{m.name}", m) for m in done]
    members = (
        zip_pdf_members(path) if ext == ".zip" else archive_pdf_members(path, run=run)
    )
    for k, (name, body) in enumerate(members):
        member = path.with_name(f"{path.stem}_m{k}.pdf")
        if not member.exists():
            write_bytes_atomic(member, body)
        out.append((f"{path.name}:{name}", member))
    return out


def ocr_pdf(pdf: Path, work: Path, pages: int, run: Runner) -> str:
    """OCR text of the first ``pages`` pages (images made in ``work``)."""
    work.mkdir(parents=True, exist_ok=True)
    out = []
    for i in range(1, pages + 1):
        prefix = work / f"{pdf.stem}_p{i}"
        run(["pdftoppm", "-r", "200", "-gray", "-png", "-singlefile",
             "-f", str(i), "-l", str(i), str(pdf), str(prefix)])  # fmt: skip
        img = prefix.with_name(prefix.name + ".png")
        if img.exists():
            out.append(run(["tesseract", str(img), "-", "-l", "spa+eng"]))
            img.unlink()
        else:
            out.append("")
    return OCR_MARK + "\n" + PAGE_BREAK.join(out)


def pdf_text(
    pdf: Path,
    txt_dir: Path,
    run: Runner | None = None,
    ocr_max_pages: int = 12,
) -> str:
    """Layout text of a PDF (cached in ``txt_dir``); pages split by ``\\f``.

    A PDF without a text layer (under 30 characters a page) of at most
    ``ocr_max_pages`` pages is read with OCR instead (0 disables OCR)."""
    txt = txt_dir / (pdf.stem + ".txt")
    if txt.exists():
        return txt.read_text(encoding="utf-8")
    run = run or run_tool
    text = run(["pdftotext", "-layout", "-enc", "UTF-8", str(pdf), "-"])
    pages = max(text.count(PAGE_BREAK), 1)
    if len(text.strip()) < 30 * pages and pages <= ocr_max_pages:
        text = ocr_pdf(pdf, txt_dir / "ocr_work", pages, run)
    txt_dir.mkdir(parents=True, exist_ok=True)
    write_text_atomic(txt, text)
    return text


def page_of(text: str, needle: str) -> int:
    """1-based page of the first occurrence of ``needle`` (0 = absent)."""
    pos = text.find(needle)
    if pos < 0:
        return 0
    return text.count(PAGE_BREAK, 0, pos) + 1


def extract_all(annexes: Iterable[tuple[Path, Path]], jobs: int = 4) -> int:
    """Fill the text cache of many ``(annex, txt dir)`` pairs in parallel
    (the work is in the poppler / tesseract subprocesses); returns the
    number of PDFs read."""

    def one(item: tuple[Path, Path]) -> int:
        annex, txt_dir = item
        n = 0
        for _, pdf in pdf_files(annex):
            try:
                pdf_text(pdf, txt_dir)
                n += 1
            except OSError as e:
                logger.warning("%s: %s", pdf, e)
        return n

    items = list(annexes)
    if jobs <= 1:
        return sum(one(i) for i in items)
    with ThreadPoolExecutor(max_workers=jobs) as pool:
        return sum(pool.map(one, items))
