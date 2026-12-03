# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Public CNE / SEC data of the Chilean VAD 2020-2024 process, read at run time.

Nothing here is committed data: the CNE publishes the files without a
licence statement, so they are downloaded by :func:`fetch` (or placed by
hand) into a data directory and parsed on every run.  The readers only
need the file paths; the layout below is what :func:`fetch` writes:

======================  ==================================================
key                     file (source archive -> member)
======================  ==================================================
``anexo5_dir``          ``Anexo 5-VAD ATD<n>.xlsx`` (RE 908 zip ->
                        ``Anexo cálculo VAD.zip``)
``re908_pdf``           RE CNE 908/2022 (informe técnico VAD 2020-2024)
``reports_dir``         consultant final reports ``...VAD-ATD<n>.pdf``
``lengths_xlsx``        ``Longitud de redes.xlsx`` (SEC, km 31-12-2020)
``atd_model_xlsm``      ``Modelo ATD_ITD_rect.xlsm`` (sheet ``km - kW``)
``eyp_csv``             ``EyP2020.csv`` (monthly sales by tariff / comuna)
``inventory``           ``Base Instalaciones VNR_Dic2020 V2.xlsx`` (SEC
                        installations inventory) or a ``.parquet`` copy
======================  ==================================================

PDF text comes from ``pdftotext -layout`` (poppler); spreadsheets are
read with openpyxl in read-only mode (macros are never run).  Every
reader returns plain dicts so the derivation in :mod:`.atd_params` can
cite the cell / table it used.
"""

from __future__ import annotations

import io
import logging
import re
import shutil
import subprocess
import urllib.request
import zipfile
from collections.abc import Iterable
from pathlib import Path
from typing import Any

from gtopt_shared import safe_archive

log = logging.getLogger(__name__)

#: Reference company of each área típica, VAD 2020-2024 (RE CNE 908/2022,
#: Tabla 1-1; ATDs fixed by RE CNE 40/2020): ATD -> (SEC company id, name).
ATD_REFERENCE: dict[int, tuple[int, str]] = {
    1: (10, "Enel Distribución"),
    2: (25, "Edelmag"),
    3: (6, "Chilquinta"),
    4: (18, "CGE"),
    5: (23, "Saesa"),
    6: (22, "Frontel"),
    7: (14, "EEPA"),
    8: (36, "Cooprel"),
    9: (29, "CEC"),
    10: (33, "Copelec"),
    11: (40, "CRELL"),
    12: (34, "Coelcha"),
}

#: Public sources: key -> (archive URL, member path inside the archive or
#: None for a plain file).  The 2022/07 ``Anexos.zip`` (area-typing
#: study 2024-2028, 235 MB) is read by HTTP range requests, member by
#: member.
SOURCES: dict[str, tuple[str, str | None]] = {
    "re908_zip": (
        "https://www.cne.cl/wp-content/uploads/2022/12/"
        "RE-CNE-N-908-Aprueba-IT-Calculo-VAD-2020-2024.zip",
        None,
    ),
    "reports_zip": (
        "https://www.cne.cl/wp-content/uploads/2022/06/"
        "Informes-Estudio-VAD-2020-2024.zip",
        None,
    ),
    "lengths_xlsx": (
        "https://www.cne.cl/wp-content/uploads/2022/07/Anexos.zip",
        "Anexos/Informacion de entrada/Informado SEC/Longitud de redes.xlsx",
    ),
    "atd_model_xlsm": (
        "https://www.cne.cl/wp-content/uploads/2022/07/Anexos.zip",
        "Anexos/Modelo ATD_ITD_rect.xlsm",
    ),
    "eyp_csv": (
        "https://www.cne.cl/wp-content/uploads/2022/07/Anexos.zip",
        "Anexos/Informacion de entrada/Calculo kW/EyP2020.csv",
    ),
    "inventory": (
        "https://www.cne.cl/wp-content/uploads/2022/07/Anexos.zip",
        "Anexos/Informacion de entrada/Informado SEC/"
        "Base Instalaciones VNR_Dic2020 V2.xlsx",
    ),
    "itp58_pdf": (
        "https://www.cne.cl/wp-content/uploads/2026/01/"
        "RE-CNE-N58-2026-Aprueba-ITPv2-VAD-24-28.pdf",
        None,
    ),
}

_UA = {"User-Agent": "gtopt-opendss2gtopt/0.1"}


# --------------------------------------------------------------------------
# download helper
# --------------------------------------------------------------------------
def _request(url: str, **kw: Any) -> urllib.request.Request:
    """HTTP(S) request; any other scheme (``file:`` ...) is refused."""
    if not url.startswith(("https://", "http://")):
        raise ValueError(f"refusing non-HTTP URL {url!r}")
    return urllib.request.Request(url, **kw)  # noqa: S310


class _HttpRange(io.RawIOBase):
    """Seekable read-only view of a remote file through HTTP ranges."""

    def __init__(self, url: str) -> None:
        super().__init__()
        self.url = url
        self.pos = 0
        req = _request(url, method="HEAD", headers=_UA)
        with urllib.request.urlopen(req, timeout=120) as resp:  # noqa: S310
            self.size = int(resp.headers["Content-Length"])

    def seekable(self) -> bool:
        return True

    def readable(self) -> bool:
        return True

    def tell(self) -> int:
        return self.pos

    def seek(self, offset: int, whence: int = 0) -> int:
        base = (0, self.pos, self.size)[whence]
        self.pos = base + offset
        return self.pos

    def readinto(self, buf: Any) -> int:
        if self.pos >= self.size:
            return 0
        end = min(self.size, self.pos + len(buf)) - 1
        hdr = dict(_UA, Range=f"bytes={self.pos}-{end}")
        req = _request(self.url, headers=hdr)
        with urllib.request.urlopen(req, timeout=300) as resp:  # noqa: S310
            data = resp.read()
        buf[: len(data)] = data
        self.pos += len(data)
        return len(data)


def _download(url: str, dest: Path) -> None:
    dest.parent.mkdir(parents=True, exist_ok=True)
    req = _request(url, headers=_UA)
    with urllib.request.urlopen(req, timeout=300) as resp, open(dest, "wb") as fh:  # noqa: S310
        shutil.copyfileobj(resp, fh, 1 << 20)


def _extract_member(url: str, member: str, dest: Path) -> None:
    dest.parent.mkdir(parents=True, exist_ok=True)
    raw = io.BufferedReader(_HttpRange(url), buffer_size=1 << 20)
    with zipfile.ZipFile(raw) as zf:
        safe_archive.check_zip(zf, [zf.getinfo(member)])
        with zf.open(member) as src:
            safe_archive.copy_file_limited(src, dest, what=f"{url}!{member}")


def _unzip_matching(archive: Path, dest: Path, pattern: str) -> list[Path]:
    """Extract members of *archive* whose name matches *pattern*; nested
    ``.zip`` members are opened recursively."""
    out: list[Path] = []
    with zipfile.ZipFile(archive) as zf:
        # Downloaded data: cap members and total size (zip bombs).
        safe_archive.check_zip(zf)
        for name in zf.namelist():
            if name.startswith("__MACOSX") or name.endswith("/"):
                continue
            base = Path(name).name
            if name.lower().endswith(".zip"):
                inner = dest / base
                with zf.open(name) as src, open(inner, "wb") as dst:
                    shutil.copyfileobj(src, dst)
                out += _unzip_matching(inner, dest, pattern)
                inner.unlink()
            elif re.search(pattern, base):
                target = dest / base
                with zf.open(name) as src, open(target, "wb") as dst:
                    shutil.copyfileobj(src, dst)
                out.append(target)
    return out


def fetch(
    data_dir: str | Path, *, keys: Iterable[str] | None = None
) -> dict[str, Path]:
    """Download the public files into *data_dir* (idempotent).

    Returns the :func:`default_paths` of *data_dir*.  Nothing is
    downloaded for files already present.
    """
    root = Path(data_dir)
    paths = default_paths(root)
    want = set(keys) if keys is not None else set(SOURCES)
    if "re908_zip" in want and not (
        paths["re908_pdf"].is_file() and any(paths["anexo5_dir"].glob("Anexo 5*"))
    ):
        url = SOURCES["re908_zip"][0]
        tmp = root / "re908.zip"
        _download(url, tmp)
        paths["anexo5_dir"].mkdir(parents=True, exist_ok=True)
        _unzip_matching(tmp, paths["anexo5_dir"], r"^Anexo 5-VAD ATD\d+\.xlsx$")
        for pdf in _unzip_matching(tmp, root, r"908.*\.pdf$"):
            pdf.rename(paths["re908_pdf"])
        tmp.unlink()
    if "reports_zip" in want and not any(paths["reports_dir"].glob("*ATD*.pdf")):
        tmp = root / "reports.zip"
        _download(SOURCES["reports_zip"][0], tmp)
        paths["reports_dir"].mkdir(parents=True, exist_ok=True)
        _unzip_matching(tmp, paths["reports_dir"], r"VAD-ATD\d+\.pdf$")
        tmp.unlink()
    for key in ("lengths_xlsx", "atd_model_xlsm", "eyp_csv", "itp58_pdf"):
        if key in want and not paths[key].is_file():
            url, member = SOURCES[key]
            if member is None:
                _download(url, paths[key])
            else:
                _extract_member(url, member, paths[key])
    if "inventory" in want and not paths["inventory"].is_file():
        alt = paths["inventory"].with_suffix(".xlsx")
        if not alt.is_file():
            url, member = SOURCES["inventory"]
            if member is None:
                raise RuntimeError("inventory source has no archive member")
            _extract_member(url, member, alt)
        paths["inventory"] = alt
    return paths


#: Default data root: a local mirror of the public sources in the
#: ``fuentes`` layout (see :func:`fuentes_paths`); override with
#: ``--data-dir`` or ``GTOPT_VAD_DATA``.
DEFAULT_DATA_DIR = Path("~/data/fuentes").expanduser()


def fuentes_paths(root: str | Path) -> dict[str, Path]:
    """File layout of a ``fuentes`` mirror: ``cne/vad/`` (the unpacked CNE
    archives: ``x_it908`` RE 908, ``x_it908_anexo`` its Anexo 5,
    ``x_inf`` consultant reports, ``atd2428/Anexos`` the 2024-28 input
    annexes) and ``sec/inventario_vnr/inst_v2.parquet``."""
    r = Path(root)
    vad = r / "cne" / "vad"
    inp = vad / "atd2428" / "Anexos" / "Informacion de entrada"
    inv = r / "sec" / "inventario_vnr" / "inst_v2.parquet"
    if not inv.is_file():
        inv = inv.with_suffix(".xlsx")
    re908 = sorted((vad / "x_it908").glob("RE CNE N 908*.pdf"))
    return {
        "anexo5_dir": vad / "x_it908_anexo" / "Anexo cálculo VAD",
        "re908_pdf": re908[0] if re908 else vad / "x_it908" / "re908.pdf",
        "reports_dir": vad / "x_inf",
        "lengths_xlsx": inp / "Informado SEC" / "Longitud de redes.xlsx",
        "atd_model_xlsm": vad / "atd2428" / "Anexos" / "Modelo ATD_ITD_rect.xlsm",
        "eyp_csv": inp / "Calculo kW" / "EyP2020.csv",
        "inventory": inv,
        "itp58_pdf": vad / "dl" / "itp58.pdf",
    }


def default_paths(data_dir: str | Path) -> dict[str, Path]:
    """File layout of *data_dir*: a ``fuentes`` mirror (has ``cne/vad``,
    :func:`fuentes_paths`) or a flat directory written by :func:`fetch`."""
    root = Path(data_dir)
    if (root / "cne" / "vad").is_dir():
        return fuentes_paths(root)
    inv = root / "inventory.parquet"
    if not inv.is_file() and (root / "inventory.xlsx").is_file():
        inv = root / "inventory.xlsx"
    return {
        "anexo5_dir": root / "anexo5",
        "re908_pdf": root / "re908.pdf",
        "reports_dir": root / "reports",
        "lengths_xlsx": root / "Longitud de redes.xlsx",
        "atd_model_xlsm": root / "Modelo ATD_ITD_rect.xlsm",
        "eyp_csv": root / "EyP2020.csv",
        "inventory": inv,
        "itp58_pdf": root / "itp58.pdf",
    }


# --------------------------------------------------------------------------
# small parsing helpers
# --------------------------------------------------------------------------
def csv_number(text: str) -> float:
    """Number of the EyP CSV: decimal comma (``58663,2``) or, in some
    count columns, a decimal point (``1311.155``)."""
    s = text.strip()
    if s in ("", "-"):
        return 0.0
    return float(s.replace(",", ".")) if "," in s else float(s)


def cl_number(text: str) -> float:
    """Chilean-formatted number: ``1.234.567,8`` -> 1234567.8; ``-`` -> 0."""
    s = text.strip().replace("%", "")
    if s in ("", "-"):
        return 0.0
    return float(s.replace(".", "").replace(",", "."))


def pdf_text(path: str | Path) -> str:
    """Layout-preserving text of a PDF (``pdftotext -layout``)."""
    exe = shutil.which("pdftotext")
    if exe is None:
        raise RuntimeError("pdftotext (poppler-utils) is needed to read the PDFs")
    res = subprocess.run(  # noqa: S603
        [exe, "-layout", str(path), "-"],
        check=True,
        capture_output=True,
    )
    return res.stdout.decode("utf-8", errors="replace")


# --------------------------------------------------------------------------
# consultant final report (one PDF per ATD)
# --------------------------------------------------------------------------
#: Row order of "Cuadro 3-9: Costo de las Instalaciones para el año base":
#: (naturaleza, item, subitem key).
CUADRO_3_9_ROWS: tuple[tuple[str, str, str], ...] = (
    ("AT", "A", "km"),
    ("AT", "A", "poles"),
    ("AT", "A", "structures"),
    ("AT", "A", "equipment"),
    ("AT", "A", "grounding"),
    ("AT", "A", "other"),
    ("AT", "S", "km"),
    ("AT", "S", "vaults"),
    ("AT", "S", "ducts_km"),
    ("AT", "S", "equipment"),
    ("AT", "S", "grounding"),
    ("AT", "S", "other"),
    ("SD", "A", "transformers"),
    ("SD", "A", "structures"),
    ("SD", "A", "equipment"),
    ("SD", "A", "other"),
    ("SD", "S", "transformers"),
    ("SD", "S", "vaults"),
    ("SD", "S", "equipment"),
    ("SD", "S", "other"),
    ("SD", "O", "transformers"),
    ("SD", "O", "civil"),
    ("SD", "O", "kiosk"),
    ("SD", "O", "equipment"),
    ("SD", "O", "other"),
    ("BT", "A", "km"),
    ("BT", "A", "poles"),
    ("BT", "A", "structures"),
    ("BT", "A", "equipment"),
    ("BT", "A", "grounding"),
    ("BT", "A", "other"),
    ("BT", "S", "km"),
    ("BT", "S", "vaults"),
    ("BT", "S", "ducts_km"),
    ("BT", "S", "equipment"),
    ("BT", "S", "grounding"),
    ("BT", "S", "other"),
)

_ROW_RE = re.compile(
    r"(\d\d)\s+[A-Za-zÁÉÍÓÚáéíóúñ.\s/]+?\s+(km|c/u)\s+([\d.\-]+)\s+([\d.\-]+)\s*$"
)


def parse_installations_table(
    text: str,
) -> dict[tuple[str, str, str], dict[str, float]]:
    """Cuadro 3-9 of a consultant report: quantity and VNR [CLP of Dec of
    the base year] of the empresa modelo by (AT/SD/BT, A/S/O, subitem)."""
    lines = text.splitlines()
    starts = [
        i
        for i, ln in enumerate(lines)
        if "Costo de las Instalaciones para el a" in ln and "Cuadro" in ln
    ]
    if not starts:
        raise ValueError("Cuadro 3-9 (Costo de las Instalaciones) not found")
    rows: list[tuple[float, float]] = []
    for ln in lines[starts[-1] :]:
        if rows and re.search(r"^\s*Total\b|\bTotal\s+[\d.]+\s+[\d.]+\s*$", ln):
            break
        m = _ROW_RE.search(ln)
        if m:
            rows.append((cl_number(m.group(3)), cl_number(m.group(4))))
    if len(rows) < len(CUADRO_3_9_ROWS):
        raise ValueError(f"Cuadro 3-9: {len(rows)} rows, expected >= 37")
    return {
        key: {"qty": q, "vnr_clp": v}
        for key, (q, v) in zip(CUADRO_3_9_ROWS, rows, strict=False)
    }


_LF_KEYS = ("b0", "b1", "b2", "k0", "k1", "k2")


def parse_load_factor_params(text: str) -> dict[str, float]:
    """Cuadro 3-1 of a consultant report: load-factor curve parameters
    (FC BT b0..b2, FC MT k0..k2) and the coincident asymptotes."""
    start = text.rfind("Parámetros de factor de carga")
    if start < 0:
        raise ValueError("Cuadro 3-1 (Parámetros de factor de carga) not found")
    block = text[start : start + 4000]
    out: dict[str, float] = {}
    for key in _LF_KEYS:
        m = re.search(rf"\b{key}\s+([\d,]+)", block)
        if m is None:
            raise ValueError(f"Cuadro 3-1: {key} not found")
        out[key] = cl_number(m.group(1))
    coin = re.findall(r"Coincidente en ([DG])x\s+([\d,]+)", block)
    if len(coin) < 4:
        raise ValueError("Cuadro 3-1: coincident factors not found")
    out["bt_coinc_dx"] = cl_number(coin[0][1])
    out["bt_coinc_gx"] = cl_number(coin[1][1])
    out["mt_coinc_dx"] = cl_number(coin[2][1])
    out["mt_coinc_gx"] = cl_number(coin[3][1])
    return out


_BALANCE_ROWS = {
    "at_input": r"Total ingresado a distribución AT",
    "at_losses": r"Pérdidas eficientes en distribución AT",
    "at_sales": r"Ventas Reguladas en AT",
    "bt_input": r"Total ingresado a distribución BT",
    "tx_losses": r"Pérdidas en transformadores AT/BT",
    "bt_line_losses": r"Pérdidas en líneas distribución BT",
    "bt_losses": r"Total de pérdidas en BT",
    "bt_sales": r"Ventas Reguladas en BT",
}


def parse_energy_balance(text: str) -> dict[str, dict[str, float]]:
    """Cuadro 3-13 (base-year energy and power balance): energy [MWh],
    coincident peak at distribution peak PMCD [MW], power coincident with
    generation [MW] and the distribution load factor [-] of each row."""
    start = text.rfind("Balance de Energía y Potencia año")
    if start < 0:
        raise ValueError("Cuadro 3-13 (Balance de Energía y Potencia) not found")
    block = text[start : start + 6000]
    out: dict[str, dict[str, float]] = {}
    for key, label in _BALANCE_ROWS.items():
        m = re.search(
            label + r"[^\n]*?\s(\d{4})\s+([\d.]+)\s+([\d.]+)\s+([\d.]+)\s+([\d,]+)%",
            block,
        )
        if m is None:
            continue
        out[key] = {
            "energy_mwh": cl_number(m.group(2)),
            "pmcd_mw": cl_number(m.group(3)),
            "pcg_mw": cl_number(m.group(4)),
            "load_factor": cl_number(m.group(5)) / 100.0,
        }
    if "at_input" not in out or "bt_input" not in out:
        raise ValueError("Cuadro 3-13: AT / BT input rows not found")
    return out


# --------------------------------------------------------------------------
# RE 908 (PDF): VNR by ATD
# --------------------------------------------------------------------------
_VNR_COLS = ("AT-A", "AT-S", "SD-A", "SD-S", "SD-O", "BT-A", "BT-S", "total")


def parse_re908_vnr(text: str, year: int = 2020) -> dict[int, dict[str, float]]:
    """RE 908 Tabla 3-2..3-7 (base VNR of electrical installations by ATD,
    thousand CLP of Dec 2019) for *year*.  Rows are numbered in order (the
    PDF misprints ATD 9 as 8)."""
    m = re.search(
        rf"Dimensionamiento VNR base de instalaciones eléctricas por Área Típica"
        rf" de Distribución - {year}",
        text,
    )
    if m is None:
        raise ValueError(f"RE 908: base VNR table for {year} not found")
    out: dict[int, dict[str, float]] = {}
    for ln in text[m.end() : m.end() + 6000].splitlines():
        parts = ln.split()
        if len(parts) == 9 and re.fullmatch(r"\d{1,2}", parts[0]):
            atd = len(out) + 1
            out[atd] = {
                c: cl_number(v) * 1000.0
                for c, v in zip(_VNR_COLS, parts[1:], strict=True)
            }
            if atd == 12:
                break
    if len(out) != 12:
        raise ValueError(f"RE 908: {len(out)} ATD rows in the {year} table")
    return out


def parse_re908_vad(text: str, year: int = 2020) -> dict[int, dict[str, float]]:
    """RE 908 Tabla Resumen (VADAT, VADBT, VADSD [CLP/kW-yr]; fixed
    charges CFE.. [CLP/customer-yr]) for *year*."""
    m = re.search(
        rf"Resultados Valor Agregado de Distribución por Área Típica - Año {year}", text
    )
    if m is None:
        raise ValueError(f"RE 908: summary table for {year} not found")
    out: dict[int, dict[str, float]] = {}
    keys = ("VADAT", "VADBT", "VADSD", "CFE", "CFD", "CFH", "CFU")
    for ln in text[m.end() : m.end() + 4000].splitlines():
        parts = ln.split()
        if len(parts) >= 14 and re.fullmatch(r"\d{1,2}", parts[0]):
            atd = int(parts[0])
            out[atd] = {k: cl_number(v) for k, v in zip(keys, parts[1:8], strict=True)}
            if len(out) == 12:
                break
    return out


#: RE 908 tables of the VAD cost stack, ``key -> (title regex with
#: ``{year}``, column names, scale to CLP)``.  Every table has one row per
#: ATD (1..12, in order); a ``-`` cell is 0.  Sections: 3.1.6 (VNR, aVI,
#: AEIR of the electrical installations), 3.2-3.3 (metering), 3.4 (BMI),
#: 3.5 (empresa modelo totals), 4.7 (COyM), 5 (fixed costs), 6.4 (loss
#: expansion factors).
_AT_BT4 = ("AT-A", "AT-S", "BT-A", "BT-S")
RE908_STACK_TABLES: dict[str, tuple[str, tuple[str, ...], float]] = {
    "vnr_quality": (
        r"Tabla 3-\d+: Dimensionamiento VNR para calidad de suministro por "
        r"Área Típica de Distribución - {year}",
        _AT_BT4,
        1000.0,
    ),
    "avi_inst": (
        r"Tabla 3-\d+: Resultados de aVI del dimensionamiento de las "
        r"instalaciones eléctricas por ATD - {year}",
        (*_AT_BT4, "total"),
        1.0,
    ),
    "aeir_inst": (
        r"Tabla 3-\d+: Resultados del AEIR del dimensionamiento de las "
        r"instalaciones eléctricas por ATD - {year}",
        (*_AT_BT4, "total"),
        1.0,
    ),
    "avi_meas": (
        r"Tabla 3-\d+: Anualidad de la inversión por concepto de sistemas de "
        r"medida y monitoreo por ATD - {year}",
        (*_AT_BT4, "total"),
        1.0,
    ),
    "avi_bmi": (
        r"Tabla 3-\d+: Anualidad de la inversión de bienes muebles e inmuebles "
        r"para cada Área Típica . {year}",
        (
            "land",
            "buildings",
            "vehicles",
            "equipment",
            "office",
            "hardware",
            "software",
            "other",
            "total",
        ),
        1.0,
    ),
    "avi_em": (
        r"Tabla 3-\d+: Anualidad de los costos de inversión de las instalaciones "
        r"de la Empresa Modelo . {year}",
        (*_AT_BT4, "total"),
        1.0,
    ),
    "aeir_em": (
        r"Tabla 3-\d+: Ajuste por efectos del impuesto a la renta de las "
        r"instalaciones de la Empresa Modelo . {year}",
        (*_AT_BT4, "total"),
        1.0,
    ),
    "coym": (
        r"Tabla 4-\d+: Resultados del dimensionamiento de las componentes de "
        r"gasto por Área Típica - {year}",
        (*_AT_BT4, "total"),
        1.0,
    ),
    "cf": (
        r"Tabla 5-\d+: Resumen de costos fijos por Área Típica de Distribución, "
        r"{year}",
        (
            "CEXAV",
            "CEXLMME",
            "CEXLMMD",
            "CEXLMMH",
            "CEXLMUM",
            "CEXFCMT",
            "CEXFCUM",
            "total",
        ),
        1.0,
    ),
    "fep": (
        r"Tabla 6-\d+:? Factores de expansión de pérdidas por ATD - Año {year}",
        ("PMPAG", "PMPAD", "PMEA", "PMPBG", "PMPBD", "PMEB"),
        1.0,
    ),
}

_NUM_TOKEN = re.compile(r"^-?[\d.]+(,\d+)?$|^-$")


def parse_atd_rows(
    text: str, title: str, ncols: int, *, window: int = 8000
) -> dict[int, list[float]]:
    """Rows of a per-ATD table of a CNE PDF: the first 12 lines after the
    title (regex *title*) that start with an ATD label (``1``..``12`` or
    ``ATD1``) and end with *ncols* numbers (Chilean format, ``-`` = 0).
    Rows are numbered in order (the PDFs misprint some labels)."""
    m = re.search(title, text)
    if m is None:
        raise ValueError(f"table not found: {title!r}")
    out: dict[int, list[float]] = {}
    for ln in text[m.end() : m.end() + window].splitlines():
        parts = ln.split()
        if len(parts) < ncols + 1:
            continue
        if not re.fullmatch(r"(ATD)?\d{1,2}", parts[0]):
            continue
        vals = parts[-ncols:]
        if not all(_NUM_TOKEN.match(v) for v in vals):
            continue
        out[len(out) + 1] = [cl_number(v) for v in vals]
        if len(out) == 12:
            break
    if len(out) != 12:
        raise ValueError(f"{len(out)} ATD rows under {title!r}")
    return out


def parse_re908_stack(
    text: str, year: int = 2020
) -> dict[str, dict[int, dict[str, float]]]:
    """Every :data:`RE908_STACK_TABLES` table of RE 908 for *year*:
    ``key -> ATD -> column -> value [CLP of Dec 2019]`` (``fep`` as
    factors)."""
    out: dict[str, dict[int, dict[str, float]]] = {}
    for key, (title, cols, scale) in RE908_STACK_TABLES.items():
        rows = parse_atd_rows(text, title.format(year=year), len(cols))
        out[key] = {
            atd: {c: v * scale for c, v in zip(cols, vals, strict=True)}
            for atd, vals in rows.items()
        }
    return out


# --------------------------------------------------------------------------
# ITP v2 VAD 2024-2028 (RE CNE 58/2026): totals by ATD
# --------------------------------------------------------------------------
#: Reference company of each ATD of the 2024-2028 process (RE 58/2026,
#: Tabla 2-1; ATDs fixed by RE CNE 589/2022): ATD -> (SEC id, name).  The
#: SEC id of Edelaysén is not used by the 2020-24 data (None).
ATD_REFERENCE_2428: dict[int, tuple[int | None, str]] = {
    1: (10, "Enel Distribución"),
    2: (18, "CGE"),
    3: (6, "Chilquinta"),
    4: (23, "Saesa"),
    5: (22, "Frontel"),
    6: (None, "Edelaysén"),
    7: (14, "EEPA"),
    8: (36, "Cooprel"),
    9: (29, "CEC"),
    10: (33, "Copelec"),
    11: (40, "CRELL"),
    12: (34, "Coelcha"),
}

#: ITP v2 tables (year rows x 12 ATD columns, millions of CLP of Dec of the
#: base year 2022): key -> title regex.
ITP58_TABLES: dict[str, str] = {
    "vnr_base": r"Tabla 4-2: Dimensionamiento VNR red base de instalaciones eléctricas\.",
    "vnr_quality": r"Tabla 4-3: Dimensionamiento VNR incremental para calidad de suministro\.",
    "avi_inst": r"Tabla 4-4: Resultados de aVI del dimensionamiento de las "
    r"instalaciones eléctricas\.",
    "aeir_inst": r"Tabla 4-5: Resultados del AEIR del dimensionamiento de las "
    r"instalaciones eléctricas\.",
    "avi_em": r"Tabla 4-12: aVI total de las instalaciones de la empresa modelo\.",
    "aeir_em": r"Tabla 4-13: AEIR total de las instalaciones de la empresa modelo\.",
    "coym": r"Tabla 5-1: Resultados del dimensionamiento de las componentes de gasto\.",
}


def parse_itp58_totals(text: str, year: int = 2022) -> dict[str, dict[int, float]]:
    """Per-ATD totals of the ITP v2 VAD 2024-2028 tables
    (:data:`ITP58_TABLES`) for *year* [CLP of Dec 2022], plus ``VADAT``,
    ``VADBT``, ``VADSD`` (Tabla 8-1, CLP/kW-yr) and the loss expansion
    factors (Tabla 8-3)."""
    out: dict[str, dict[int, float]] = {}
    for key, title in ITP58_TABLES.items():
        # the table body, not the index line ("....... 23")
        hits = [
            m
            for m in re.finditer(title, text)
            if "...." not in text[m.end() : m.end() + 40]
        ]
        if not hits:
            raise ValueError(f"ITP v2: {key} table not found")
        block = text[hits[0].end() : hits[0].end() + 3000]
        for ln in block.splitlines():
            parts = ln.split()
            if len(parts) == 13 and parts[0] == str(year):
                out[key] = {
                    atd: cl_number(v) * 1.0e6
                    for atd, v in enumerate(parts[1:], start=1)
                }
                break
        else:
            raise ValueError(f"ITP v2: {key} row {year} not found")
    for key, title, cols in (
        (
            "vad",
            r"Tabla 8-1: Valores agregados de distribución\.",
            ("VADAT", "VADBT", "VADSD"),
        ),
        (
            "fep",
            r"Tabla 8-3: Factores de expansión de pérdidas\.",
            ("PMPAG", "PMPAD", "PMEA", "PMPBG", "PMPBD", "PMEB"),
        ),
    ):
        hits = [
            m
            for m in re.finditer(title, text)
            if "...." not in text[m.end() : m.end() + 40]
        ]
        if not hits:
            raise ValueError(f"ITP v2: {key} table not found")
        for c in cols:
            out[c] = {}
        for ln in text[hits[0].end() : hits[0].end() + 12000].splitlines():
            parts = ln.split()
            if len(parts) == 2 + len(cols) and parts[0] == str(year):
                atd = int(parts[1])
                for c, v in zip(cols, parts[2:], strict=True):
                    out[c][atd] = cl_number(v)
        if len(out[cols[0]]) != 12:
            raise ValueError(f"ITP v2: {len(out[cols[0]])} ATD rows in {key}")
    return out


# --------------------------------------------------------------------------
# RE 908 Anexo 5 (one workbook per ATD)
# --------------------------------------------------------------------------
def _open_xlsx(path: str | Path) -> Any:
    import openpyxl  # noqa: PLC0415  # pylint: disable=import-outside-toplevel

    return openpyxl.load_workbook(path, read_only=True, data_only=True)


def read_anexo5(path: str | Path, year: int = 2019) -> dict[str, Any]:
    """Network cost block of an Anexo 5 workbook for *year*.

    From sheet ``VNR red+ntd+medSMMC+dG`` (columns I/L/O/R: VNR of the
    base network, of the NTD quality works, of the SMMC meters and the
    total; J/S: their annuity), summed over the IPC/CPI index split, by
    ``AT-A``, ``AT-S``, ``BT-A``, ``BT-S`` [CLP of Dec 2019]; from sheet
    ``VAD`` the COyM (column L) and the kW of the year (columns CC/CD/CE:
    KWAT, KWBT, KWSD) and the VAD [CLP/kW-yr] (CK..CN).
    """
    wb = _open_xlsx(path)
    net: dict[str, dict[str, float]] = {}
    ws = wb["VNR red+ntd+medSMMC+dG"]
    for row in ws.iter_rows(min_row=9, values_only=True):
        if len(row) < 20 or row[4] != year:
            continue
        key = f"{row[5]}-{row[6]}"
        acc = net.setdefault(
            key,
            {"vnr_base": 0.0, "vnr_ntd": 0.0, "vnr_smmc": 0.0, "vnr": 0.0, "avnr": 0.0},
        )
        acc["vnr_base"] += float(row[8] or 0.0)
        acc["vnr_ntd"] += float(row[11] or 0.0)
        acc["vnr_smmc"] += float(row[14] or 0.0)
        acc["vnr"] += float(row[17] or 0.0)
        acc["avnr"] += float(row[18] or 0.0)
    ws = wb["VAD"]
    kw: dict[str, float] = {}
    vad: dict[str, float] = {}
    for row in ws.iter_rows(min_row=15, values_only=True):
        if len(row) < 12:
            continue
        if row[3] == year and row[4] in ("AT", "BT"):
            key = f"{row[4]}-{row[5]}"
            net.setdefault(key, {}).setdefault("coym", 0.0)
            net[key]["coym"] += float(row[11] or 0.0)
            if not kw and len(row) > 82 and isinstance(row[80], (int, float)):
                kw = {"AT": float(row[80]), "BT": float(row[81]), "SD": float(row[82])}
        if len(row) > 91 and row[88] == year and isinstance(row[89], (int, float)):
            vad = {
                "VADAT": float(row[89]),
                "VADBT": float(row[90]),
                "VADSD": float(row[91]),
            }
    wb.close()
    return {"network": net, "kw": kw, "vad": vad, "year": year}


# --------------------------------------------------------------------------
# area-typing study 2024-2028 inputs (SEC data of 2020)
# --------------------------------------------------------------------------
_LEN_COLS = {
    1: ("MT", "A", "2ph"),
    2: ("MT", "A", "1ph"),
    3: ("MT", "A", "neutral"),
    4: ("MT", "A", "3ph"),
    6: ("MT", "S", "2ph"),
    7: ("MT", "S", "1ph"),
    8: ("MT", "S", "3ph"),
    11: ("BT", "A", "2ph"),
    12: ("BT", "A", "1ph"),
    13: ("BT", "A", "neutral"),
    14: ("BT", "A", "3ph"),
    16: ("BT", "S", "2ph"),
    17: ("BT", "S", "1ph"),
    18: ("BT", "S", "neutral"),
    19: ("BT", "S", "3ph"),
}


def read_network_lengths(
    path: str | Path,
) -> dict[int, dict[tuple[str, str, str], float]]:
    """``Longitud de redes.xlsx`` sheet ``Resumen`` (SEC, 31-12-2020): km of
    network by company and (MT/BT, aéreo/subterráneo, phases)."""
    wb = _open_xlsx(path)
    ws = wb["Resumen"]
    out: dict[int, dict[tuple[str, str, str], float]] = {}
    for row in ws.iter_rows(min_row=7, values_only=True):
        if not isinstance(row[0], (int, float)):
            continue
        out[int(row[0])] = {
            key: float(row[col] or 0.0)
            for col, key in _LEN_COLS.items()
            if col < len(row)
        }
    wb.close()
    return out


def read_km_kw(path: str | Path) -> dict[int, dict[str, float]]:
    """Sheet ``km - kW`` of the area-typing model (2020): km of AT/BT
    network and kW (coincident with the distribution peak, from the 2020
    sales) by company."""
    wb = _open_xlsx(path)
    ws = wb["km - kW"]
    out: dict[int, dict[str, float]] = {}
    for row in ws.iter_rows(min_row=5, max_row=60, values_only=True):
        if len(row) < 10 or not isinstance(row[1], (int, float)) or row[2] is None:
            continue
        if not isinstance(row[3], (int, float)):
            continue
        out[int(row[1])] = {
            "km_at": float(row[3]),
            "km_bt": float(row[4]),
            "kw_total": float(row[6]),
            "kw_bt": float(row[7]),
            "kw_at": float(row[8]),
            "kw_at_network": float(row[9]),
        }
    wb.close()
    return out


def read_customers(path: str | Path, *, month: int = 12) -> dict[int, dict[str, float]]:
    """``EyP2020.csv``: customers by company in *month* of 2020, split AT
    (tariffs AT*) / BT, the 12-month energy (E1 + E2, kWh) and the number
    of primary substations (``Id_SE primaria``) that serve the company."""
    import csv  # noqa: PLC0415  # pylint: disable=import-outside-toplevel

    out: dict[int, dict[str, Any]] = {}
    with open(path, encoding="cp1252", newline="") as fh:
        rdr = csv.reader(fh, delimiter=";")
        head = next(rdr)
        idx = {h: i for i, h in enumerate(head)}
        i_emp = idx["Id_Empresa"]
        i_mes = idx["Mes"]
        i_tar = idx["Tarifa"]
        i_n = idx["Cantidad_clientes"]
        i_e1, i_e2 = idx["E1"], idx["E2"]
        i_se = idx["Id_SE primaria"]
        for row in rdr:
            emp = int(csv_number(row[i_emp]))
            acc = out.setdefault(
                emp,
                {
                    "customers_at": 0.0,
                    "customers_bt": 0.0,
                    "energy_kwh": 0.0,
                    "subst": set(),
                },
            )
            e = csv_number(row[i_e1]) + max(csv_number(row[i_e2]), 0.0)
            acc["energy_kwh"] += e
            acc["subst"].add(row[i_se])
            mes = int(csv_number(row[i_mes]))
            if mes != month:
                continue
            tar = row[i_tar].split("_")[-1].upper()
            n = csv_number(row[i_n])
            if tar.startswith("AT") or row[i_tar] in (
                "No_Regulados",
                "Ventas_Otras_Dx",
            ):
                acc["customers_at"] += n
            else:
                acc["customers_bt"] += n
    res: dict[int, dict[str, float]] = {}
    for emp, acc in out.items():
        res[emp] = {
            "customers_at": acc["customers_at"],
            "customers_bt": acc["customers_bt"],
            "customers": acc["customers_at"] + acc["customers_bt"],
            "energy_mwh": acc["energy_kwh"] / 1000.0,
            "primary_substations": float(len(acc["subst"])),
        }
    return res


# --------------------------------------------------------------------------
# SEC installations inventory (VNR Dec 2020)
# --------------------------------------------------------------------------
_INV_COLS = ("empresa_id", "cudn", "tipo_tension_id", "estado", "Cantidad", "VNR")
_INV_SHEET = "Res_BC_VNR_2020_VAL_V8_Comu_CNE"


def read_inventory(
    path: str | Path, companies: Iterable[int] | None = None
) -> list[dict[str, Any]]:
    """Active rows (estado ``A``) of the SEC installations inventory:
    company, constructive-unit code (CUDN), voltage (1 = MT, 2 = BT),
    quantity and VNR [CLP].  Reads a ``.parquet`` copy or the original
    ``.xlsx``."""
    want = set(companies) if companies is not None else None
    p = Path(path)
    rows: list[dict[str, Any]] = []
    if p.suffix == ".parquet":
        import pyarrow.parquet as pq  # noqa: PLC0415  # pylint: disable=import-outside-toplevel

        tab = pq.read_table(p, columns=list(_INV_COLS)).to_pylist()
        for r in tab:
            if r["estado"] == "A" and (want is None or r["empresa_id"] in want):
                rows.append(r)
        return rows
    wb = _open_xlsx(p)
    ws = wb[_INV_SHEET] if _INV_SHEET in wb.sheetnames else wb.worksheets[0]
    it = ws.iter_rows(values_only=True)
    head = [str(h) for h in next(it)]
    col = {h: head.index(h) for h in _INV_COLS}
    for row in it:
        if row[col["estado"]] != "A":
            continue
        emp = int(row[col["empresa_id"]])
        if want is not None and emp not in want:
            continue
        rows.append({h: row[col[h]] for h in _INV_COLS})
    wb.close()
    return rows
