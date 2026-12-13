# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""CLI de ``model_import``: flatten (OMC o fixture) -> borrador models.json.

Uso::

    python -m model_import <library_path> <Class.Fully.Qualified> [--out DIR]
    python -m model_import --from-fixture FILE [--out DIR]

Escribe ``<model>.models.json`` (borrador en el schema ``gtopt-stab-models/1``)
y ``<model>.decisions.json`` (lista de decisiones de la revisión asistida).
Con ``--from-fixture`` se carga un FlatModel serializado (``gtopt-stab-flat/1``)
para desarrollo sin OMC.  Taxonomía de salida: 0 ok, 2 error de uso/entrada,
1 fallo del flatten/emisión.
"""

from __future__ import annotations

import argparse
import json
import re
import sys
from pathlib import Path
from typing import Sequence

from model_import._emit import emit_model
from model_import._model import MODELS_FORMAT, FlatModel, load_flat_fixture
from model_import._omc import OMCError, flatten_model

#: Nombre del modelo / del archivo de salida: un solo componente, sin
#: separadores (el nombre termina siendo un nombre de archivo).
_MODEL_NAME_RE = re.compile(r"^[A-Za-z_][A-Za-z0-9_]*$")


def make_parser() -> argparse.ArgumentParser:
    """El parser de argumentos de la CLI."""
    parser = argparse.ArgumentParser(
        prog="model_import",
        description="Importador de modelos dinámicos (OpenIPSL/Dynawo) a un "
        "borrador models.json (formato gtopt-stab-models/1) + lista de "
        "decisiones para la revisión asistida.",
        formatter_class=argparse.RawDescriptionHelpFormatter,
        epilog="""
ejemplos:
  # flatten con OMC desde el repo de OpenIPSL
  python -m model_import ~/git/OpenIPSL OpenIPSL.Electrical.Controls.SEXS \\
      --out catalog/pending/

  # desarrollo sin OMC: flatten grabado en JSON (gtopt-stab-flat/1)
  python -m model_import --from-fixture tests/fixtures/sexs_flat.json --out /tmp/
""",
    )
    parser.add_argument(
        "library_path",
        type=Path,
        nargs="?",
        default=None,
        help=".mo o directorio de la librería Modelica (p. ej. OpenIPSL)",
    )
    parser.add_argument(
        "class_name",
        nargs="?",
        default=None,
        help="clase completamente calificada (OpenIPSL.Electrical...)",
    )
    parser.add_argument(
        "--from-fixture",
        type=Path,
        metavar="FILE",
        default=None,
        help="cargar un FlatModel serializado (gtopt-stab-flat/1) en vez de correr OMC",
    )
    parser.add_argument(
        "--out",
        type=Path,
        metavar="DIR",
        default=Path("."),
        help="directorio de salida (default: directorio actual)",
    )
    parser.add_argument(
        "--target",
        choices=("machine", "converter"),
        default="machine",
        help="ámbito del dispositivo que anima el modelo (default: machine)",
    )
    parser.add_argument(
        "--model-name",
        metavar="NAME",
        default=None,
        help="nombre del modelo en el draft (default: último segmento de la "
        "clase en minúsculas)",
    )
    parser.add_argument(
        "--reference",
        metavar="TEXT",
        default=None,
        help="campo reference obligatorio del schema (default: referencia al "
        "flatten con validación pendiente)",
    )
    return parser


def _load_flat(args: argparse.Namespace, parser: argparse.ArgumentParser) -> FlatModel:
    """Flatten según la fuente elegida (fixture o OMC)."""
    if args.from_fixture is not None:
        if args.library_path is not None or args.class_name is not None:
            parser.error("--from-fixture no admite argumentos posicionales")
        try:
            return load_flat_fixture(args.from_fixture)
        except (OSError, ValueError, KeyError) as exc:
            parser.error(f"--from-fixture {args.from_fixture}: {exc}")
    if args.library_path is None or args.class_name is None:
        parser.error(
            "se requiere <library_path> <class_name> o bien --from-fixture FILE"
        )
    try:
        return flatten_model(args.library_path, args.class_name)
    except OMCError as exc:
        raise SystemExit(f"model_import: error: {exc}") from None


def main(argv: Sequence[str] | None = None) -> int:
    """Console entry point."""
    parser = make_parser()
    args = parser.parse_args(argv)
    if args.model_name is not None and not _MODEL_NAME_RE.fullmatch(args.model_name):
        parser.error(f"--model-name inválido: {args.model_name!r}")
    flat = _load_flat(args, parser)

    result = emit_model(
        flat,
        model_name=args.model_name,
        target=args.target,
        reference=args.reference,
    )
    args.out.mkdir(parents=True, exist_ok=True)
    out_dir = args.out.resolve()
    models_path = args.out / f"{result.draft.model}.models.json"
    decisions_path = args.out / f"{result.draft.model}.decisions.json"
    for path in (models_path, decisions_path):
        if path.resolve().parent != out_dir:
            parser.error(f"la salida escapa del directorio pedido: {path.name!r}")
    models_path.write_text(
        json.dumps(
            {
                "format": MODELS_FORMAT,
                "model_array": [result.draft.to_dict()],
            },
            indent=2,
        )
        + "\n",
        encoding="utf-8",
    )
    decisions_path.write_text(
        json.dumps([d.to_dict() for d in result.decisions], indent=2) + "\n",
        encoding="utf-8",
    )
    print(
        f"{flat.class_name} -> {models_path} "
        f"({len(result.draft.blocks)} bloques, {len(result.draft.edges)} aristas, "
        f"{len(result.decisions)} decisiones en {decisions_path})"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
