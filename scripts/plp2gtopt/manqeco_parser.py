# -*- coding: utf-8 -*-

"""Parser for ``plpmanqeco.dat`` (ecological minimum flows).
CEN ships the file with the monthly PLP since October 2026.  Layout (the
public CEN65 PLP code has no reader for it; the layout is read from the
file's own comments)::

    # Numero Centrales con caudal ecologicos
    N
    # Nombre de central con caudal ecologico
    'NAME'
      # Numero caudales aguas arriba, numero de etapas con restriccion
      NUp NEta
      # Nombres caudales naturales aguas arriba
      'UPSTREAM_1'            (NUp names, one per line)
      # Etapa, Caudal minimo [m3/s]
      IEta QMin               (NEta rows)

Each entry is stored as ``{"name", "upstream", "stage", "qmin"}`` with
``stage`` an int32 array of PLP stage numbers and ``qmin`` a float64
array in m³/s.  Stages not listed carry no minimum.
"""

from typing import Any, Dict, List, Optional

from .base_parser import BaseParser


class ManqecoParser(BaseParser):
    """Parser for ``plpmanqeco.dat`` ecological minimum flows."""

    @property
    def eco_flows(self) -> List[Dict[str, Any]]:
        """Return the ecological-flow entries."""
        return self.get_all()

    @property
    def num_eco_flows(self) -> int:
        """Return the number of centrals with an ecological flow."""
        return len(self.eco_flows)

    def parse(self, parsers: Optional[dict[str, Any]] = None) -> None:
        """Parse the file and populate the entries."""
        self.validate_file()
        lines = self._read_non_empty_lines()
        try:
            if not lines:
                raise ValueError(f"{self.file_path}: empty ecological-flow file")
            idx = self._next_idx(-1, lines)
            num_centrals = self._parse_int(lines[idx])
            for _ in range(num_centrals):
                idx = self._next_idx(idx, lines)
                name = self._unquote(lines[idx])

                idx = self._next_idx(idx, lines)
                parts = lines[idx].split()
                if len(parts) < 2:
                    raise ValueError(
                        f"{self.file_path}: '{name}' needs 'NUp NEta', "
                        f"got {lines[idx]!r}"
                    )
                num_up = self._parse_int(parts[0])
                num_stages = self._parse_int(parts[1])

                upstream: List[str] = []
                for _ in range(num_up):
                    idx = self._next_idx(idx, lines)
                    upstream.append(self._unquote(lines[idx]))

                next_idx, cols = self._parse_numeric_block(
                    lines, idx + 1, num_stages, int_cols=(0,), float_cols=(1,)
                )
                idx = next_idx - 1
                if cols[0].size != num_stages:
                    raise ValueError(
                        f"{self.file_path}: '{name}' truncated: "
                        f"{cols[0].size} of {num_stages} stage rows"
                    )
                qmin = cols[1]
                if (qmin < 0.0).any():
                    raise ValueError(
                        f"{self.file_path}: '{name}' has a negative minimum flow"
                    )
                self._append(
                    {
                        "name": name,
                        "upstream": upstream,
                        "stage": cols[0],
                        "qmin": qmin,
                    }
                )
        except IndexError as exc:
            raise ValueError(
                f"{self.file_path}: truncated ecological-flow file"
            ) from exc
        finally:
            lines.clear()

    @staticmethod
    def _unquote(line: str) -> str:
        """Central name without its quotes (``'NAME'`` -> ``NAME``)."""
        return line.strip().strip("'\"").strip()

    def get_eco_flow_by_name(self, name: str) -> Dict[str, Any] | None:
        """Entry of central *name* (``None`` when absent)."""
        return self.get_item_by_name(name)
