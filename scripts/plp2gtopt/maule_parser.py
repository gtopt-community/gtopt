# -*- coding: utf-8 -*-

"""Parser for plpmaulen.dat format files containing Maule irrigation agreement data.

This parser reads the PLP Maule irrigation convention file which defines
the multi-zone water rights allocation between ENDESA/Enel and irrigators
for the Laguna del Maule / Colbun reservoir system.

File format (plpmaulen.dat)::

  # comments are allowed (lines starting with #)
  # Nombre Central Embalse Maule
  'LMAULE'
  # Nombre Central Laguna Invernada
  'CIPRESES'
  # Nombre Central Embalse Melado
  'PEHUENCHE'
  # Nombre Central Embalse Colbun
  'COLBUN'
  # Numero Caudales Hoya Intermedia
  N
  # Nombre Caudales Hoya Intermedia
  'name1' ... 'nameN'
  # VEmbalseUtilMin (en 10^3 m3)
  ...
  (see inline comments for remaining fields)

Field map: CEN65 ``genpdmaule.f`` ``LeeMaule``.  Every data line is
read like the Fortran list-directed ``READ(URead, *)``: the first N
whitespace-separated tokens are taken and any extra token is ignored,
and logicals follow the Fortran rule (optional ``.``, then ``T``/``F``).

Two formats are accepted:

* **legacy** (CEN runs up to 2025-10): the file ends at the
  "Costo regla no embalsar Invernada" line (itself optional).
* **2026-10** (CEN Programación Mensual Oct 2026): three lines are
  widened -- ``VDerElectAnuMax`` gains a 2nd value ``VDerElectAnuMin``,
  the Armerillo flag line gains 2 flags ("descuenta rebalses del
  balance", "limite derechos elec") and the Economias Invernada line
  gains a 4th field "Activas" -- and five blocks are appended:

  1. loss % per irrigation withdrawal (one value per district);
  2. Acuerdo Optimizacion Distribucion Aguas: active flag + 1-Sep
     Laguna del Maule threshold volume (10^3 m3);
  3. monthly irrigation % below the threshold (Maule + Res. 105);
  4. initial saved volume in Colbun (10^3 m3), value of irrigation
     served from savings, max return factor;
  5. monthly modulation (%) of the savings return.

  The public CEN65 ``LeeMaule`` stops after ``CostoEmbalsar,
  CostoNoEmbalsar`` (genpdmaule.f:1799-1806), so the layout of the
  widened fields and the five blocks is inferred from the file and
  its comment lines, not from PLP code.  Each new block is matched
  against a keyword of its comment line; a block that does not match,
  or any further data line, is reported with a WARNING naming the block
  and is not parsed.

The new fields are parsed and carried in :attr:`MauleParser.config`
but are not mapped into the gtopt model (savings are not modelled yet).  Parsed fields
that the model does not use are reported with a WARNING when they hold
a non-neutral value.

See also:
  plp_implementation.md -- detailed field documentation
"""

import logging
from pathlib import Path
from typing import Any, Dict, List, Optional, Tuple

from .base_parser import BaseParser
from .compressed_open import compressed_open

logger = logging.getLogger(__name__)

# Trailing blocks of the 2026-10 format, in file order:
# (block id, keyword expected in the block's comment line).
_TRAILING_BLOCKS: Tuple[Tuple[str, str], ...] = (
    ("district_losses", "perdida"),
    ("optim_agreement", "acuerdo"),
    ("pct_riego_bajo_umbral", "umbral"),
    ("savings", "ahorrado"),
    ("savings_return_modulation", "devoluci"),
)


def _fortran_bool(token: str) -> bool:
    """Parse a Fortran list-directed logical (``T``, ``.TRUE.``, ``f``...)."""
    text = token.strip().upper().lstrip(".")
    if text.startswith("T"):
        return True
    if text.startswith("F"):
        return False
    raise ValueError(f"Invalid Fortran logical value: {token!r}")


class MauleParser(BaseParser):
    """Parser for plpmaulen.dat files containing Maule convention data.

    Extracts reservoir zone thresholds, water rights categories, monthly
    schedules, irrigation withdrawal districts, and cost parameters needed
    to emit FlowRight, VolumeRight, and RightJunction entities.
    """

    def __init__(self, file_path: str | Path) -> None:
        super().__init__(file_path)
        self._config: Dict[str, Any] = {}
        self._lines: List[str] = []
        self._labels: List[str] = []

    @property
    def config(self) -> Dict[str, Any]:
        """Return the parsed Maule convention configuration."""
        return self._config

    # ------------------------------------------------------------------
    # Line access helpers
    # ------------------------------------------------------------------

    def _read_labeled_lines(self) -> Tuple[List[str], List[str]]:
        """Return the data lines and, per data line, its comment label.

        A data line is a stripped, non-empty line that does not start
        with ``#`` (same filter as :meth:`_read_non_empty_lines`).  Its
        label is the text of the last comment line between it and the
        previous data line (``""`` when there is none).
        """
        with compressed_open(self.file_path) as f:
            content = f.read()
        lines: List[str] = []
        labels: List[str] = []
        label = ""
        for raw in content.splitlines():
            text = raw.strip()
            if not text:
                continue
            if text.startswith("#"):
                label = text.lstrip("#").strip()
                continue
            lines.append(text)
            labels.append(label)
            label = ""
        return lines, labels

    def _tokens(self, idx: int, count: int, what: str) -> List[str]:
        """Return the first *count* tokens of data line *idx*.

        Mirrors a list-directed Fortran ``READ``: extra tokens are
        ignored; fewer tokens than *count* is an error.
        """
        parts = self._lines[idx].split()
        if len(parts) < count:
            raise ValueError(
                f"plpmaulen.dat: {what} needs {count} value(s), "
                f"got {len(parts)} in line: {self._lines[idx]!r}"
            )
        return parts[:count]

    def _float(self, idx: int, what: str, scale: float = 1.0) -> float:
        """Return the first token of line *idx* as a float times *scale*."""
        return float(self._tokens(idx, 1, what)[0]) * scale

    def _int(self, idx: int, what: str) -> int:
        """Return the first token of line *idx* as an int."""
        return self._parse_int(self._tokens(idx, 1, what)[0])

    def _bool(self, idx: int, what: str) -> bool:
        """Return the first token of line *idx* as a Fortran logical."""
        return _fortran_bool(self._tokens(idx, 1, what)[0])

    def _floats(self, idx: int, count: int, what: str) -> List[float]:
        """Return the first *count* tokens of line *idx* as floats."""
        return [float(v) for v in self._tokens(idx, count, what)]

    def _optional_extra(self, idx: int, position: int) -> Optional[str]:
        """Return token *position* of line *idx*, or None when absent."""
        parts = self._lines[idx].split()
        return parts[position] if len(parts) > position else None

    # ------------------------------------------------------------------
    # Parse
    # ------------------------------------------------------------------

    def parse(self, parsers: Optional[Dict[str, Any]] = None) -> None:
        """Parse the plpmaulen.dat file and populate the data structure."""
        self.validate_file()

        self._lines, self._labels = self._read_labeled_lines()
        lines = self._lines
        if not lines:
            raise ValueError("The plpmaulen.dat file is empty or malformed.")

        cfg = self._config
        idx = 0
        kilo = 1.0 / 1000.0  # 10^3 m3 (dam3) -> hm3

        # --- Central names ---
        for key in (
            "central_maule",  # Embalse Maule (typically LMAULE)
            "central_invernada",  # Laguna Invernada (typically CIPRESES)
            "central_melado",  # Embalse Melado (typically PEHUENCHE)
            "central_colbun",  # Embalse Colbun (typically COLBUN)
        ):
            cfg[key] = self._parse_name(lines[idx])
            idx = self._next_idx(idx, lines)

        # --- Intermediate basin flows ---
        num_intermediate = self._int(idx, "NumAflHoyaInt")
        idx = self._next_idx(idx, lines)

        intermediate_names: List[str] = []
        for _ in range(num_intermediate):
            intermediate_names.append(self._parse_name(lines[idx]))
            idx = self._next_idx(idx, lines)
        cfg["intermediate_basins"] = intermediate_names

        # --- Volume thresholds (all in 10^3 m3 = dam3, stored in hm3) ---
        for key in (
            "v_util_min",
            "v_reserva_extraord",
            "v_reserva_ordinaria",
            "v_der_riego_temp_max",
        ):
            cfg[key] = self._float(idx, key, kilo)
            idx = self._next_idx(idx, lines)

        # VDerElectAnuMax [, VDerElectAnuMin (2026-10 format)]
        cfg["v_der_elect_anu_max"] = self._float(idx, "VDerElectAnuMax", kilo)
        extra = self._optional_extra(idx, 1)
        cfg["v_der_elect_anu_min"] = None if extra is None else float(extra) * kilo
        idx = self._next_idx(idx, lines)

        cfg["v_comp_elec_max"] = self._float(idx, "VCompElecMax", kilo)
        idx = self._next_idx(idx, lines)

        # --- Initial volumes (10^3 m3 -> hm3) ---
        for key in (
            "v_gasto_elec_men_ini",
            "v_gasto_elec_anu_ini",
            "v_gasto_riego_ini",
            "v_gasto_rext_elec_ini",
            "v_gasto_rext_riego_ini",
            "v_der_rext_elec_ini",
            "v_der_rext_riego_ini",
            "v_comp_elec_ini",
            "v_econ_inver_ini",
        ):
            cfg[key] = self._float(idx, key, kilo)
            idx = self._next_idx(idx, lines)

        # --- Flow limits (m3/s) ---
        cfg["gasto_elec_men_max"] = self._float(idx, "GastoElecMenMax")
        idx = self._next_idx(idx, lines)

        cfg["gasto_elec_dia_max"] = self._float(idx, "GastoElecDiaMax")
        idx = self._next_idx(idx, lines)

        # Monthly modulation of daily max electric in reserve (%)
        cfg["mod_elec_reserva"] = self._floats(idx, 12, "PGastoElecDiaMaxMenRes")
        idx = self._next_idx(idx, lines)

        # Descuenta caudales derechos electricos del balance en Armerillo
        # [, descuenta rebalses del balance, limite derechos elec (2026-10)]
        cfg["descuenta_elec_armerillo"] = self._bool(idx, "DescGastoElecArmr")
        for pos, key in (
            (1, "descuenta_rebalses_armerillo"),
            (2, "limite_derechos_elec"),
        ):
            extra = self._optional_extra(idx, pos)
            cfg[key] = None if extra is None else _fortran_bool(extra)
        idx = self._next_idx(idx, lines)

        # Gasto Riego Maximo [m3/seg]
        cfg["gasto_riego_max"] = self._float(idx, "GastoRiegoMax")
        idx = self._next_idx(idx, lines)

        # Caudal Maule Minimo para embalsar + RelaxInvern [+ NoDesembInv]
        parts = self._tokens(idx, 2, "GastoMauleMin, RelaxInvern")
        cfg["caudal_min_embalsa"] = float(parts[0])
        cfg["flag_embalsa_1"] = _fortran_bool(parts[1])
        extra = self._optional_extra(idx, 2)
        cfg["flag_embalsa_2"] = False if extra is None else _fortran_bool(extra)
        idx = self._next_idx(idx, lines)

        # Valor Riego servido Conv Maule & Res 105
        values = self._floats(idx, 2, "ValorRiegoMaule, ValorRiego105")
        cfg["valor_riego_maule"], cfg["valor_riego_res105"] = values
        idx = self._next_idx(idx, lines)

        # Costo Riego no servido Conv Maule & Res 105
        values = self._floats(idx, 2, "CostoRiegoNSMaule, CostoRiegoNS105")
        cfg["costo_riego_ns_maule"], cfg["costo_riego_ns_res105"] = values
        idx = self._next_idx(idx, lines)

        # Porcentaje de riego mensuales Maule (12 values)
        cfg["pct_riego_mensual"] = self._floats(idx, 12, "PRiegoMaule")
        idx = self._next_idx(idx, lines)

        # Agnos iniciales de porcentajes manuales
        cfg["n_agnos_pct_manual"] = self._int(idx, "NYear (PRiegoMaule)")
        idx = self._next_idx(idx, lines)

        # Porcentajes manuales: NYear rows of 12 values (genpdmaule.f
        # reads exactly NYear rows — one per plpeta.dat year).
        rows: List[List[float]] = []
        for _ in range(cfg["n_agnos_pct_manual"]):
            rows.append(self._floats(idx, 12, "PRiegoMauleAnual"))
            idx = self._next_idx(idx, lines)
        cfg["pct_riego_manual"] = rows

        # Ano modulacion automatica (0 = desactivado)
        cfg["ano_mod_auto"] = self._int(idx, "AnoModQRiegoRes")
        idx = self._next_idx(idx, lines)

        # Factor caudales futuros
        cfg["factor_caudales_futuros"] = self._float(idx, "FactCauFutRiego")
        idx = self._next_idx(idx, lines)

        # Modulacion automatica afecta Res 105
        cfg["mod_auto_res105"] = self._bool(idx, "AutModRes105")
        idx = self._next_idx(idx, lines)

        # Volumen acumulado derechos riego para terminar temporada
        # (12 values, 10^3 m3 -> hm3)
        cfg["vol_acum_riego_temp"] = [
            v * kilo for v in self._floats(idx, 12, "VolMaxDerRiegoAcum")
        ]
        idx = self._next_idx(idx, lines)

        # Dias acumulados para terminar temporada (12 values)
        cfg["dias_acum_temp"] = [
            self._parse_int(v) for v in self._tokens(idx, 12, "DiasTempRiegoAcum")
        ]
        idx = self._next_idx(idx, lines)

        # Porcentaje derechos electricos / riego en reserva
        cfg["pct_elec_reserva"] = self._float(idx, "PorcQNIDE")
        idx = self._next_idx(idx, lines)

        cfg["pct_riego_reserva"] = self._float(idx, "PorcQNIDR")
        idx = self._next_idx(idx, lines)

        # Caudales riego Res 105 mensuales (12 values, m3/s)
        cfg["caudal_res105"] = self._floats(idx, 12, "QRiego105")
        idx = self._next_idx(idx, lines)

        # Agnos iniciales Res 105 manuales
        cfg["n_agnos_res105_manual"] = self._int(idx, "NYear (QRiego105)")
        idx = self._next_idx(idx, lines)

        # Caud Res 105 manuales: NYear rows of 12 values.
        rows_105: List[List[float]] = []
        for _ in range(cfg["n_agnos_res105_manual"]):
            rows_105.append(self._floats(idx, 12, "QRiego105Anual"))
            idx = self._next_idx(idx, lines)
        cfg["caudal_res105_manual"] = rows_105

        # --- Withdrawal districts ---
        num_retiros = self._int(idx, "NumRetRiego")
        idx = self._next_idx(idx, lines)

        district_names: List[str] = []
        for _ in range(num_retiros):
            district_names.append(self._parse_name(lines[idx]))
            idx = self._next_idx(idx, lines)

        # Porcentajes de retiro
        district_pcts = self._floats(idx, num_retiros, "PRetRiego")
        idx = self._next_idx(idx, lines)

        # Holgura en retiro de riego (T/F per district)
        district_slack = [
            _fortran_bool(p) for p in self._tokens(idx, num_retiros, "HolgRiego")
        ]
        idx = self._next_idx(idx, lines)

        cfg["districts"] = [
            {
                "name": district_names[i],
                "percentage": district_pcts[i],
                "has_slack": district_slack[i],
            }
            for i in range(num_retiros)
        ]

        # --- Bocatoma Canelon ---
        cfg["bocatoma_canelon"] = self._parse_name(lines[idx])
        idx = self._next_idx(idx, lines)

        cfg["costo_canelon"] = self._float(idx, "CostoCanelon")
        idx = self._next_idx(idx, lines)

        # Indice extraccion Colbun con cota 425
        cfg["idx_extrac_colbun_425"] = self._int(idx, "IExtr425")
        idx = self._next_idx(idx, lines)

        # Volumen Cota Disponibilidad 425 (10^3 m3 -> hm3)
        cfg["v_cota_425"] = self._float(idx, "Vol425", kilo)
        idx = self._next_idx(idx, lines)

        # Economias Invernada: uso en Reserva, acumulables, Costo
        # [, Activas (2026-10 format)]
        parts = self._tokens(idx, 3, "EconInvern (UsoEnReserva, AcumAnual, Costo)")
        cfg["econ_inver_uso_reserva"] = _fortran_bool(parts[0])
        cfg["econ_inver_acumulables"] = _fortran_bool(parts[1])
        cfg["econ_inver_costo"] = float(parts[2])
        extra = self._optional_extra(idx, 3)
        cfg["econ_inver_activas"] = None if extra is None else _fortran_bool(extra)
        idx += 1

        # Costo de embalsar / "Penalizadores Convenio" (optional)
        # PLP (genpdmaule.f:1797): CostoEmbalsar applied to IQHINV
        # (invernada_storage flow), CostoNoEmbalsar applied to IQHNEIN
        # (invernada_bypass flow).  Defaults: 1500/1000 (read with
        # IOSTAT: a missing or unreadable line falls back to them).
        cfg["costo_embalsar"] = 1500.0
        cfg["costo_no_embalsar"] = 1000.0
        if idx < len(lines):
            parts = lines[idx].split()
            try:
                cfg["costo_embalsar"] = float(parts[0])
                cfg["costo_no_embalsar"] = float(parts[1]) if len(parts) > 1 else 1000.0
            except (IndexError, ValueError):
                cfg["costo_embalsar"] = 1500.0
                cfg["costo_no_embalsar"] = 1000.0
            idx += 1

        # Backward compatibility: keep penalizador_1/2 as aliases
        cfg["penalizador_1"] = cfg["costo_embalsar"]
        cfg["penalizador_2"] = cfg["costo_no_embalsar"]

        # --- 2026-10 trailing blocks (no public PLP reader) ---
        idx = self._parse_trailing_blocks(idx, num_retiros)
        self._warn_unknown_lines(idx)
        self._warn_unmodelled_fields()

        # Store as single item for BaseParser compatibility
        self._append({"name": "maule_convention", **cfg})

    # ------------------------------------------------------------------
    # 2026-10 extensions
    # ------------------------------------------------------------------

    def _parse_trailing_blocks(self, idx: int, num_retiros: int) -> int:
        """Parse the optional 2026-10 trailing blocks; return the next index.

        Blocks are read in file order while lines remain.  A block whose
        comment label does not contain the expected keyword stops the
        scan (it is then reported by :meth:`_warn_unknown_lines`); a
        block with no comment line is read positionally.
        """
        cfg = self._config
        kilo = 1.0 / 1000.0
        parsed: List[str] = []
        for block, keyword in _TRAILING_BLOCKS:
            if idx >= len(self._lines):
                break
            label = self._labels[idx]
            if label and keyword not in label.lower():
                break
            if block == "district_losses":
                losses = self._floats(idx, num_retiros, "loss % per withdrawal")
                cfg["pct_perdida_retiro"] = losses
                for district, loss in zip(cfg["districts"], losses):
                    district["loss_percentage"] = loss
            elif block == "optim_agreement":
                parts = self._tokens(idx, 2, "optimisation agreement")
                cfg["acuerdo_optim_activo"] = _fortran_bool(parts[0])
                cfg["v_umbral_septiembre"] = float(parts[1]) * kilo
            elif block == "pct_riego_bajo_umbral":
                cfg["pct_riego_bajo_umbral"] = self._floats(
                    idx, 12, "irrigation % below threshold"
                )
            elif block == "savings":
                values = self._floats(idx, 3, "savings (Vini, value, factor)")
                cfg["v_ahorro_colbun_ini"] = values[0] * kilo
                cfg["valor_riego_ahorro"] = values[1]
                cfg["factor_devolucion_max"] = values[2]
            else:  # savings_return_modulation
                cfg["mod_devolucion_ahorro"] = self._floats(
                    idx, 12, "savings return modulation"
                )
            parsed.append(block)
            idx += 1
        cfg["extended_blocks"] = parsed
        return idx

    def _warn_unknown_lines(self, idx: int) -> None:
        """Warn once per unparsed trailing block, naming it by its label."""
        start = idx
        while idx < len(self._lines):
            label = self._labels[idx] or "(no comment line)"
            logger.warning(
                "plpmaulen.dat %s: unknown trailing block %r (data line %d: %r)"
                " is not parsed and is ignored",
                self.file_path,
                label,
                idx + 1,
                self._lines[idx],
            )
            idx += 1
            # Lines that follow without a new comment belong to the same
            # block: skip them so each block is reported once.
            while idx < len(self._lines) and not self._labels[idx]:
                idx += 1
        self._config["unknown_trailing_lines"] = self._lines[start:]

    def _warn_unmodelled_fields(self) -> None:
        """Warn about parsed fields the gtopt model does not use.

        Fields at their neutral value (the one that leaves PLP's model
        unchanged) are not reported.
        """
        cfg = self._config
        ignored: List[str] = []
        neutral: Tuple[Tuple[str, Any], ...] = (
            ("ano_mod_auto", 0),
            ("factor_caudales_futuros", 1.0),
            ("mod_auto_res105", False),
            ("econ_inver_uso_reserva", False),
            ("econ_inver_acumulables", False),
            ("econ_inver_activas", None),
            ("v_der_elect_anu_min", None),
            ("descuenta_rebalses_armerillo", None),
            ("limite_derechos_elec", None),
        )
        for key, value in neutral:
            if cfg.get(key) is not None and cfg.get(key) != value:
                if not (value is None and cfg[key] is False):
                    ignored.append(f"{key}={cfg[key]}")
        if ignored:
            logger.warning(
                "plpmaulen.dat %s: parsed but not modelled by gtopt: %s",
                self.file_path,
                ", ".join(ignored),
            )
        if cfg.get("extended_blocks"):
            logger.warning(
                "plpmaulen.dat %s: 2026-10 blocks %s parsed but not modelled"
                " yet (Maule 2025-2035 savings agreement)",
                self.file_path,
                ", ".join(cfg["extended_blocks"]),
            )
