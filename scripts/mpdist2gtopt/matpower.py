# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Read MATPOWER ``.m`` case files of radial distribution feeders.

Only the matrices a feeder needs are read (``baseMVA``, ``bus``,
``branch``); the file is parsed as text, never executed.  MATPOWER's
distribution cases of format version 2 (``case33bw``, ``case69``,
``case136ma``, ...) store the branch impedances in ohms and the loads in
kW and convert them at the end of the file
(``mpc.branch(:, [BR_R BR_X]) = ... / (Vbase^2 / Sbase)``); a file
without that conversion is read as per-unit impedances and MW loads.
Either way :class:`MpCase` holds ohms, kW and kVAr.
"""

from __future__ import annotations

import re
import urllib.request
from dataclasses import dataclass, field
from pathlib import Path

#: MATPOWER release the cases are fetched from (BSD-3-Clause).
MATPOWER_TAG = "8.0"
MATPOWER_URL = "https://raw.githubusercontent.com/MATPOWER/matpower/{tag}/data/{name}.m"

#: Largest ``.m`` file accepted (the 136-bus case is 12 kB).
MAX_CASE_BYTES = 4 * 1024 * 1024


@dataclass(frozen=True)
class MpBus:
    """One bus: id, type (3 = slack), load [kW, kVAr], kV, p.u. bounds."""

    bus_id: int
    bus_type: int
    pd_kw: float
    qd_kvar: float
    base_kv: float
    vmax: float
    vmin: float


@dataclass(frozen=True)
class MpBranch:
    """One branch: 1-based index, ends, impedance [ohm], in service."""

    index: int
    f_bus: int
    t_bus: int
    r_ohm: float
    x_ohm: float
    in_service: bool


@dataclass
class MpCase:
    """A radial feeder read from a MATPOWER file."""

    name: str
    base_mva: float
    buses: list[MpBus]
    branches: list[MpBranch] = field(default_factory=list)

    @property
    def slack(self) -> MpBus:
        """The (single) slack bus."""
        slacks = [b for b in self.buses if b.bus_type == 3]
        if len(slacks) != 1:
            raise ValueError(f"{self.name}: expected one slack bus, got {len(slacks)}")
        return slacks[0]

    @property
    def load_kw(self) -> float:
        """Total active load [kW]."""
        return sum(b.pd_kw for b in self.buses)

    @property
    def load_kvar(self) -> float:
        """Total reactive load [kVAr]."""
        return sum(b.qd_kvar for b in self.buses)

    def tie_indices(self) -> list[int]:
        """1-based indices of the normally open branches."""
        return [br.index for br in self.branches if not br.in_service]


def _matrix(text: str, name: str) -> list[list[float]]:
    """Rows of ``mpc.<name> = [ ... ];`` as floats (comments dropped)."""
    match = re.search(rf"mpc\.{name}\s*=\s*\[(.*?)\];", text, re.S)
    if match is None:
        raise ValueError(f"no mpc.{name} matrix")
    rows: list[list[float]] = []
    for raw in match.group(1).splitlines():
        line = raw.split("%", 1)[0].strip().rstrip(";").strip()
        if line:
            rows.append([float(tok) for tok in line.replace(",", " ").split()])
    return rows


def _scalar(text: str, name: str) -> float:
    match = re.search(rf"mpc\.{name}\s*=\s*([-+0-9.eE]+)\s*;", text)
    if match is None:
        raise ValueError(f"no mpc.{name} scalar")
    return float(match.group(1))


def parse_case(text: str, name: str = "case") -> MpCase:
    """Parse the text of a MATPOWER case file."""
    base_mva = _scalar(text, "baseMVA")
    ohm_kw = bool(re.search(r"Vbase\s*\^\s*2\s*/\s*Sbase", text))
    p_scale = 1.0 if ohm_kw else 1000.0  # file MW -> kW
    buses = [
        MpBus(
            bus_id=int(r[0]),
            bus_type=int(r[1]),
            pd_kw=r[2] * p_scale,
            qd_kvar=r[3] * p_scale,
            base_kv=r[9],
            vmax=r[11],
            vmin=r[12],
        )
        for r in _matrix(text, "bus")
    ]
    if not buses:
        raise ValueError(f"{name}: no buses")
    kv = buses[0].base_kv
    z_scale = 1.0 if ohm_kw else kv * kv / base_mva  # p.u. -> ohm
    branches = [
        MpBranch(
            index=i + 1,
            f_bus=int(r[0]),
            t_bus=int(r[1]),
            r_ohm=r[2] * z_scale,
            x_ohm=r[3] * z_scale,
            in_service=r[10] != 0,
        )
        for i, r in enumerate(_matrix(text, "branch"))
    ]
    return MpCase(name=name, base_mva=base_mva, buses=buses, branches=branches)


def case_url(name: str, tag: str = MATPOWER_TAG) -> str:
    """Raw GitHub URL of MATPOWER's ``data/<name>.m`` at ``tag``."""
    if not re.fullmatch(r"[A-Za-z0-9_]+", name):
        raise ValueError(f"bad case name {name!r}")
    return MATPOWER_URL.format(tag=tag, name=name)


def fetch_case_text(name: str, cache_dir: Path, tag: str = MATPOWER_TAG) -> str:
    """The case file text, downloaded once into ``cache_dir``."""
    target = cache_dir / f"{name}-{tag}.m"
    if not target.is_file():
        url = case_url(name, tag)
        with urllib.request.urlopen(url, timeout=60) as resp:  # noqa: S310
            data = resp.read(MAX_CASE_BYTES + 1)
        if len(data) > MAX_CASE_BYTES:
            raise ValueError(f"{url}: larger than {MAX_CASE_BYTES} bytes")
        cache_dir.mkdir(parents=True, exist_ok=True)
        tmp = target.with_suffix(".part")
        tmp.write_bytes(data)
        tmp.replace(target)
    return target.read_text(encoding="utf-8")


def load_case(name: str, cache_dir: Path, tag: str = MATPOWER_TAG) -> MpCase:
    """Fetch (or read the cached copy of) a MATPOWER case and parse it."""
    return parse_case(fetch_case_text(name, cache_dir, tag), name)
