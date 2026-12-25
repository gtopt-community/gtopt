# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Command line of the PDF-table builder for the LNG tube-trailer case.

``python -m pdftables2gtopt write cases/ --pdf DataGTT.zip``
    parse DataGTT.pdf (or the dataset's ``DataGTT.zip``) and (re)write
    ``cases/lng_trailer_pgds33/*.json``
``python -m pdftables2gtopt travel --pdf DataGTT.pdf``
    print the trailer-to-station travel-time matrix
"""

from __future__ import annotations

import argparse
import sys
from pathlib import Path

from gtopt_shared.check_options import parse_args_checked
from pdftables2gtopt.model import trailer_assignment, travel_times
from pdftables2gtopt.tables import extract_text, parse_tables
from pdftables2gtopt.writer import write_case


def _load(pdf: str):
    return parse_tables(extract_text(Path(pdf)))


def _cmd_write(args: argparse.Namespace) -> int:
    t = _load(args.pdf)
    out = write_case(t, Path(args.cases_dir))
    print(f"wrote {out}")
    print("trailer -> fixed LNG tank (travel time over the road network):")
    for name, gas_node, mins in trailer_assignment(t):
        print(f"  {name:12s} gas node gn{gas_node:<2d} ({mins} min)")
    return 0


def _cmd_travel(args: argparse.Namespace) -> int:
    t = _load(args.pdf)
    times = travel_times(t)
    stations = t.storage.transport_nodes if t.storage else ()
    print("shortest travel time (min), trailer starts x storage stations")
    print("start \\ station " + " ".join(f"{s:>4d}" for s in stations))
    for start in sorted(set(t.trailers.start_nodes if t.trailers else ())):
        row = " ".join(f"{times[(start, s)]:>4d}" for s in stations)
        print(f"{start:>15d} {row}")
    return 0


def main(argv: list[str] | None = None) -> int:
    parser = argparse.ArgumentParser(prog="pdftables2gtopt")
    sub = parser.add_subparsers(dest="cmd", required=True)

    w = sub.add_parser("write", help="write the case JSON")
    w.add_argument("cases_dir", help="the gtopt cases/ directory")
    w.add_argument("--pdf", required=True, help="path to DataGTT.pdf")
    w.set_defaults(func=_cmd_write)

    tr = sub.add_parser("travel", help="trailer travel-time matrix")
    tr.add_argument("--pdf", required=True, help="path to DataGTT.pdf")
    tr.set_defaults(func=_cmd_travel)

    args = parse_args_checked(parser, argv)
    try:
        return args.func(args)
    except (OSError, ValueError) as exc:  # TableParseError is a ValueError
        print(f"pdftables2gtopt: error: {exc}", file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())
