# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Synthetic stand-ins of the public CNE / SEC VAD files (tests only).

Every number here is invented; the layout mimics the real files closely
enough for the readers of :mod:`opendss2gtopt.atd_data`.
"""

from __future__ import annotations

from pathlib import Path
from typing import Any

from opendss2gtopt import atd_data

ATDS = (1, 12)


def _cl(v: float, dec: int = 0) -> str:
    """Chilean format: thousands '.', decimal ','."""
    s = f"{v:,.{dec}f}"
    return s.replace(",", "X").replace(".", ",").replace("X", ".")


def report_text(atd: int) -> str:
    """Consultant-report text with Cuadros 3-1, 3-9 and 3-13."""
    dense = atd == 1
    rows = []
    names = (
        "Km. de Red",
        "Postes",
        "Estructuras",
        "Equipos Eléctricos",
        "Toma a Tierra",
        "Otros",
    )
    for i, (nat, item, sub) in enumerate(atd_data.CUADRO_3_9_ROWS):
        unit = "km" if sub in ("km", "ducts_km") else "c/u"
        qty = 100.0 + i if not (nat == "AT" and item == "S" and not dense) else 0.0
        vnr = qty * 1.0e6
        code = f"{(i % 6) + 1}{(i % 6) + 1}"
        rows.append(
            f"   {code}    {names[i % 6]:<20s} {unit:>4s} {_cl(qty):>12s} {_cl(vnr):>16s}"
        )
    rows.append("   11    Empalmes AT    c/u      -      -")
    rows.append(
        "                                   Total      1.468.380   875.142.776.805"
    )
    lf = "\n".join(
        [
            "Cuadro 3-1: Parámetros de factor de carga – ATD" + str(atd),
            "   FC BT     b0      0,410",
            "             b1      0,341",
            "             b2      0,015",
            "   FC MT     k0      0,663",
            "             k1      0,418",
            "             k2      0,022",
            "  Fc Coincidentes en BT   BT Coincidente en Dx   0,5010",
            "                          BT Coincidente en Gx   0,6546",
            "  Fc Coincidentes en MT   MT Coincidente en Dx   0,8920",
            "                          MT Coincidente en Gx   0,7594",
        ]
    )
    scale = 100.0 if dense else 1.0
    bal = "\n".join(
        [
            "Cuadro 3-13: Balance de Energía y Potencia año 2019",
            f"Total ingresado a distribución AT   2019   {_cl(140000 * scale)}   "
            f"{_cl(25 * scale)}   {_cl(22 * scale)}   63,14%   O",
            "Pérdidas eficientes en distribución AT   2019   "
            f"{_cl(1600 * scale)}   1   1   52,66%   P",
            f"Ventas Reguladas en AT (pto. 5.1) (5)   2019   {_cl(55000 * scale)}   7   8   89,20%",
            f"Total ingresado a distribución BT   2019   {_cl(73000 * scale)}   "
            f"{_cl(16 * scale)}   {_cl(12 * scale)}   50,23%   R",
            f"Pérdidas en transformadores AT/BT   2019   {_cl(990 * scale)}   1   1   69,51%",
            f"Total de pérdidas en BT   2019   {_cl(1600 * scale)}   1   1   57,00%   S",
            f"Ventas Reguladas en BT (pto. 5.1)   2019   {_cl(71000 * scale)}   16   12   50,10%",
        ]
    )
    return (
        "Cuadro 3-1: Parámetros de factor de carga ......... 21\n"
        + lf
        + "\n\n                Cuadro 3-9: Costo de las Instalaciones para el año base\n"
        + "\n".join(rows)
        + "\n\n"
        + bal
        + "\n"
    )


def re908_text() -> str:
    """RE 908 text with the 2020 base-VNR table and the VAD summary."""
    out = [
        "Tabla 3-3: Dimensionamiento VNR base de instalaciones eléctricas por "
        "Área Típica de Distribución - 2020",
        "   ATD   AT-A   AT-S   BT-A   BT-S   BT-S   BT-A   BT-S",
    ]
    for atd in range(1, 13):
        label = 8 if atd == 9 else atd  # the PDF misprints ATD 9
        vals = [1000.0 * atd, 0.0, 500.0, 0.0, 0.0, 400.0, 0.0]
        tot = sum(vals)
        out.append(
            f"   {label}   "
            + "   ".join("-" if v == 0 else _cl(v) for v in vals)
            + f"   {_cl(tot)}"
        )
    out.append("")
    out.append(
        "Tabla Resumen 1: Resultados Valor Agregado de Distribución por Área Típica - Año 2020"
    )
    out.append(
        " ATD  VADAT VADBT VADSD CFE CFD CFH CFU PMPAG PMPAD PMEA PMPBG PMPBD PMEB"
    )
    for atd in range(1, 13):
        out.append(
            f" {atd}  20.813  48.940  51.422  5.184  6.379  6.400  3.677  "
            "1,0193 1,0196 1,0193 1,0589 1,0601 1,0658"
        )
    return "\n".join(out) + "\n" + re908_stack_text()


#: RE 908 stack tables of 2020: title and per-column (slope, constant),
#: value = slope * ATD + constant ("-" = 0)
_STACK_ROWS: dict[str, tuple[str, list[tuple[float, float]]]] = {
    "vnr_quality": (
        "Tabla 3-9: Dimensionamiento VNR para calidad de suministro por Área Típica "
        "de Distribución - 2020",
        [(100.0, 0.0), (0.0, 0.0), (0.0, 10.0), (0.0, 0.0)],
    ),
    "avi_inst": (
        "Tabla 3-15: Resultados de aVI del dimensionamiento de las instalaciones "
        "eléctricas por ATD - 2020.",
        [(1.0e6, 0.0), (0.0, 0.0), (0.0, 5.0e5), (0.0, 0.0)],
    ),
    "aeir_inst": (
        "Tabla 3-21: Resultados del AEIR del dimensionamiento de las instalaciones "
        "eléctricas por ATD - 2020.",
        [(1.0e5, 0.0), (0.0, 0.0), (0.0, 5.0e4), (0.0, 0.0)],
    ),
    "avi_meas": (
        "Tabla 3-36: Anualidad de la inversión por concepto de sistemas de medida y "
        "monitoreo por ATD - 2020.",
        [(0.0, 1.0e4), (0.0, 0.0), (0.0, 1.0e4), (0.0, 0.0)],
    ),
    "avi_bmi": (
        "Tabla 3-48: Anualidad de la inversión de bienes muebles e inmuebles para "
        "cada Área Típica – 2020.",
        [
            (0.0, 0.0),
            (0.0, 0.0),
            (0.0, 0.0),
            (0.0, 1.0),
            (0.0, 2.0),
            (0.0, 3.0),
            (0.0, 4.0),
            (0.0, 0.0),
        ],
    ),
    "avi_em": (
        "Tabla 3-60: Anualidad de los costos de inversión de las instalaciones de la "
        "Empresa Modelo – 2020.",
        [(1.2e6, 0.0), (0.0, 0.0), (0.0, 6.0e5), (0.0, 0.0)],
    ),
    "aeir_em": (
        "Tabla 3-66: Ajuste por efectos del impuesto a la renta de las instalaciones "
        "de la Empresa Modelo – 2020.",
        [(1.2e5, 0.0), (0.0, 0.0), (0.0, 6.0e4), (0.0, 0.0)],
    ),
    "coym": (
        "Tabla 4-2: Resultados del dimensionamiento de las componentes de gasto por "
        "Área Típica - 2020.",
        [(2.0e6, 0.0), (0.0, 0.0), (0.0, 1.0e6), (0.0, 0.0)],
    ),
    "cf": (
        "Tabla 5-2: Resumen de costos fijos por Área Típica de Distribución, 2020",
        [
            (0.0, 1.0e5),
            (0.0, 2.0e5),
            (0.0, 0.0),
            (0.0, 0.0),
            (0.0, 0.0),
            (0.0, 3.0e5),
            (0.0, 0.0),
        ],
    ),
}


def re908_stack_text() -> str:
    """RE 908 cost-stack tables of 2020 (see :data:`_STACK_ROWS`)."""
    out: list[str] = []
    for key, (title, coef) in _STACK_ROWS.items():
        out += ["", "    " + title, "   ATD   cols ...", "Página 12"]
        for a in range(1, 13):
            vals = [k * a + c for k, c in coef]
            tot = [] if key == "vnr_quality" else [sum(vals)]
            label = f"ATD{a}" if key == "vnr_quality" else str(a)
            out.append(
                f"   {label}   "
                + "   ".join("-" if v == 0 else _cl(v) for v in [*vals, *tot])
            )
    out += [
        "",
        "                      Tabla 6-7: Factores de expansión de pérdidas por ATD - Año 2020",
        "  ATD  PMPAG PMPAD PMEA PMPBG PMPBD PMEB",
    ]
    for a in range(1, 13):
        out.append(f"  {a}  1,0193  1,0196  1,0193  1,0589  1,0601  1,0658")
    return "\n".join(out) + "\n"


def itp58_text() -> str:
    """ITP v2 (RE 58/2026) text: index lines, the total tables (2022 and
    2024 rows), Tabla 8-1 and Tabla 8-3."""
    out = [
        "Tabla 4-2: Dimensionamiento VNR red base de instalaciones eléctricas. ...... 23"
    ]
    for key, title in atd_data.ITP58_TABLES.items():
        out += [
            "",
            "   " + title.replace("\\.", ".").replace("\\", ""),
            "  Año  ATD1 ...",
        ]
        for year in (2022, 2024):
            k = 2.0 if key == "vnr_base" else 1.0
            out.append(
                f"  {year}  " + "  ".join(_cl(k * 1000.0 * a) for a in range(1, 13))
            )
    out += ["", "  Tabla 8-1: Valores agregados de distribución."]
    for a in range(1, 13):
        out.append(f"   2022   {a}   30.688   72.131   75.403")
    out += ["", "  Tabla 8-3: Factores de expansión de pérdidas."]
    for a in range(1, 13):
        out.append(f"   2022   {a}   1,0127  1,0132  1,0124  1,0568  1,0583  1,0617")
    return "\n".join(out) + "\n"


def fake_pdf_text(path: str | Path) -> str:
    """Stand-in for :func:`atd_data.pdf_text`."""
    name = Path(path).name
    if "itp58" in name:
        return itp58_text()
    if "908" in name or name == "re908.pdf":
        return re908_text()
    atd = int(name.rsplit("ATD", 1)[1].split(".")[0])
    return report_text(atd)


def _write_anexo5(path: Path, atd: int) -> None:
    import openpyxl  # pylint: disable=import-outside-toplevel

    wb = openpyxl.Workbook()
    ws = wb.active
    ws.title = "VNR red+ntd+medSMMC+dG"
    for _ in range(8):
        ws.append([None])
    for year in (2019, 2020):
        for tb in ("AT", "BT"):
            for asub in ("A", "S"):
                for idx in ("IPC", "CPI"):
                    row: list[Any] = [None] * 20
                    row[2] = f"{atd}-{year}-{tb}-{asub}-{idx}"
                    row[3], row[4], row[5], row[6], row[7] = atd, year, tb, asub, idx
                    row[8] = 1.0e9 * atd
                    row[11] = 1.0e7
                    row[14] = 2.0e6
                    row[17] = row[8] + row[11] + row[14]
                    row[18] = 0.065 * row[17]
                    ws.append(row)
    vad = wb.create_sheet("VAD")
    for _ in range(14):
        vad.append([None])
    r = 0
    for year in (2019, 2020):
        for tb in ("AT", "BT"):
            for asub in ("A", "S"):
                row = [None] * 92
                row[2], row[3], row[4], row[5] = atd, year, tb, asub
                row[11] = 3.0e8
                k = 1.0 if atd == 1 else 0.04
                row[80], row[81], row[82] = 2500.0 * k, 1600.0 * k, 2600.0 * k
                if r < 2:
                    row[88] = 2019 + r
                    row[89], row[90], row[91] = 20000.0, 50000.0, 53000.0
                r += 1
                vad.append(row)
    wb.save(path)


def _write_lengths(path: Path) -> None:
    import openpyxl  # pylint: disable=import-outside-toplevel

    wb = openpyxl.Workbook()
    ws = wb.active
    ws.title = "Resumen"
    for _ in range(6):
        ws.append(["header"])
    for atd in ATDS:
        cid = atd_data.ATD_REFERENCE[atd][0]
        dense = atd == 1
        row: list[Any] = [None] * 23
        row[0] = cid
        row[1] = 10.0  # MT A 2ph
        row[2] = 0.0 if dense else 200.0  # MT A 1ph
        row[4] = 300.0 if dense else 100.0  # MT A 3ph
        row[8] = 100.0 if dense else 0.0  # MT S 3ph
        row[12] = 50.0  # BT A 1ph
        row[14] = 500.0 if dense else 150.0  # BT A 3ph
        row[19] = 100.0 if dense else 0.0  # BT S 3ph
        ws.append(row)
    ws.append(["Total general"])
    wb.save(path)


def _write_atd_model(path: Path) -> None:
    import openpyxl  # pylint: disable=import-outside-toplevel

    wb = openpyxl.Workbook()
    ws = wb.active
    ws.title = "km - kW"
    for _ in range(4):
        ws.append(["x"])
    for atd in ATDS:
        cid = atd_data.ATD_REFERENCE[atd][0]
        ws.append(
            [None, cid, "Co", 410.0, 650.0, 1060.0, 3000.0, 2000.0, 1000.0, 3100.0]
        )
    ws.append([None, "Total", None, None])
    wb.save(path)


def _write_eyp(path: Path) -> None:
    head = (
        "Tipo Ingreso;Tarifa;Id_Empresa;Nombre_Empresa;Año;Mes;Id_sector;Id_comuna;"
        "Nombre_comuna;Id_SE primaria;Nombre_SE_primaria;Tipo de suministro;"
        "Cantidad_clientes;E1;E2;P1;P2;P3"
    )
    lines = [head]
    for atd in ATDS:
        cid = atd_data.ATD_REFERENCE[atd][0]
        n_bt = 30000 if atd == 1 else 1500
        for mes in (11, 12):
            for se in ("SE1", "SE2"):
                lines.append(
                    f"VENTAS_REGULADOS;BT1a;{cid},0;Co;2020,0;{mes},0;STX C;1,0;C;{se};S;1,0;"
                    f"{n_bt / 2:.3f};224704,1;-46,3;0,0;0,0;0,0"
                )
                lines.append(
                    f"VENTAS_REGULADOS;AT4.3;{cid},0;Co;2020,0;{mes},0;STX C;1,0;C;{se};S;1,0;"
                    f"10;50000,0;0,0;0,0;0,0;0,0"
                )
            lines.append(
                f"PEAJES;Peaje_BT2PP;{cid},0;Co;2020,0;{mes},0;STX C;1,0;C;SE1;S;1,0;"
                f"2;1000,0;0,0;0,0;0,0;0,0"
            )
    path.write_text("\n".join(lines) + "\n", encoding="cp1252")


def inventory_rows() -> list[dict[str, Any]]:
    """Synthetic SEC inventory rows for the ATD 1 and 12 companies."""
    rows: list[dict[str, Any]] = []

    def add(
        cid: int, code: str, tension: int, qty: float, vnr: float, estado: str = "A"
    ) -> None:
        rows.append(
            {
                "empresa_id": cid,
                "cudn": code,
                "tipo_tension_id": tension,
                "estado": estado,
                "Cantidad": qty,
                "VNR": vnr,
            }
        )

    for atd in ATDS:
        cid = atd_data.ATD_REFERENCE[atd][0]
        for s, c in ((33, 2.2e6), (70, 3.4e6), (125, 5.3e6), (236, 9.0e6)):
            add(cid, f"CDACAL3A{s:03d}000", 1, 100.0, 100.0 * c)
        for s, c in ((70, 2.4e7), (240, 5.4e7)):
            add(cid, f"CLSCCU3A{s:03d}000", 1, 10.0, 10.0 * c)
        for s, c in ((25, 2.9e6), (50, 4.0e6), (95, 4.6e6)):
            add(cid, f"CLAEAL6B{s:03d}050", 2, 100.0, 100.0 * c)
        for s, c in ((35, 1.0e7), (240, 5.4e7)):
            add(cid, f"CLSCCU6B{s:03d}120", 2, 10.0, 10.0 * c)
        for ph, kva, c in (
            (3, 150, 4.8e6),
            (3, 300, 6.3e6),
            (1, 10, 0.8e6),
            (1, 25, 1.2e6),
        ):
            add(cid, f"SA{ph}AS062{kva:04d}", 1, 50.0, 50.0 * c)
        add(cid, "PA1A10", 1, 1000.0, 3.0e9)
        add(cid, "PB1A10", 2, 1000.0, 1.0e9)
        add(cid, "ER1A10", 1, 1000.0, 5.0e8)
        add(cid, "BB1A10", 1, 100.0, 2.0e9)
        add(cid, "DB1A10", 2, 10.0, 5.0e8)
        add(cid, "QC3AI3CK01A0630", 1, 20.0, 4.0e8)
        add(cid, "F3AAAA", 1, 100.0, 1.0e8)
        add(cid, "M1AAAA", 2, 1000.0, 3.0e8)
        add(cid, "ZZZ", 2, 1.0, 1.0)
        add(cid, "CDACAL3A033000", 1, 5.0, 1.0e7, "R")
    return rows


def make_data_dir(root: Path, *, parquet: bool = True) -> dict[str, Path]:
    """Write a synthetic data directory; returns its default paths."""
    root.mkdir(parents=True, exist_ok=True)
    paths = atd_data.default_paths(root)
    paths["anexo5_dir"].mkdir(parents=True, exist_ok=True)
    paths["reports_dir"].mkdir(parents=True, exist_ok=True)
    for atd in ATDS:
        _write_anexo5(paths["anexo5_dir"] / f"Anexo 5-VAD ATD{atd}.xlsx", atd)
        (paths["reports_dir"] / f"Informe Final Estudio VAD-ATD{atd}.pdf").write_bytes(
            b"%PDF"
        )
    paths["re908_pdf"].write_bytes(b"%PDF")
    _write_lengths(paths["lengths_xlsx"])
    _write_atd_model(paths["atd_model_xlsm"])
    _write_eyp(paths["eyp_csv"])
    rows = inventory_rows()
    if parquet:
        import pyarrow as pa  # pylint: disable=import-outside-toplevel
        import pyarrow.parquet as pq  # pylint: disable=import-outside-toplevel

        pq.write_table(pa.Table.from_pylist(rows), root / "inventory.parquet")
    else:
        import openpyxl  # pylint: disable=import-outside-toplevel

        wb = openpyxl.Workbook()
        ws = wb.active
        ws.title = "Res_BC_VNR_2020_VAL_V8_Comu_CNE"
        cols = list(rows[0])
        ws.append(cols)
        for r in rows:
            ws.append([r[c] for c in cols])
        wb.save(root / "inventory.xlsx")
    return atd_data.default_paths(root)
