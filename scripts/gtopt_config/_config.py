# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Unified configuration file I/O for all gtopt scripts.

File format (INI)::

    [global]
    ai_enabled  = false
    ai_provider = claude
    ai_model    =

    [gtopt_check_json]
    check_uid_uniqueness = true
    ...

    [gtopt_check_output]
    check_load_shedding = true
    ...

    [plp2gtopt]
    compression       = zstd
    compression_level = 1
    output_format     = parquet
    input_format      = parquet
    solver_type       = sddp
    demand_fail_cost  = 1000.0
    scale_objective   = 1000.0
    discount_rate     = 0.0
    rsv_scale_mode    = auto

    [run_gtopt]
    default_threads = 0
    ...
"""

from __future__ import annotations

import configparser
import logging
import math
from collections.abc import Callable, Mapping
from pathlib import Path
from typing import TypeVar

log = logging.getLogger(__name__)

_N = TypeVar("_N", int, float)

DEFAULT_CONFIG_PATH = Path.home() / ".gtopt.conf"

# Supported AI providers (shared across all tools).
AI_PROVIDERS = ("claude", "openai", "deepseek", "github")

_GLOBAL_DEFAULTS: dict[str, str] = {
    "ai_enabled": "false",
    "ai_provider": "claude",
    "ai_model": "",
    "ai_prompt": "",
    "color": "auto",
}


def load_config(config_path: Path | None = None) -> configparser.ConfigParser:
    """Load the unified config file.

    Returns a :class:`ConfigParser` with at least a ``[global]`` section
    populated with defaults.  Missing file or parse errors are silently
    ignored (defaults are returned).
    """
    path = config_path or DEFAULT_CONFIG_PATH
    # No interpolation: a literal `%` in a value (a path, a format) is
    # data, never a `%(name)s` reference (InterpolationSyntaxError).
    parser = configparser.ConfigParser(interpolation=None)

    # Seed the [global] section with defaults
    parser["global"] = dict(_GLOBAL_DEFAULTS)

    if path.exists():
        try:
            parser.read(path, encoding="utf-8")
        except configparser.Error as exc:
            log.warning("error reading %s: %s", path, exc)

    return parser


def get_global(cfg: configparser.ConfigParser, key: str, fallback: str = "") -> str:
    """Read a value from the ``[global]`` section."""
    return cfg.get("global", key, fallback=fallback)


def get_section(
    cfg: configparser.ConfigParser,
    section: str,
    key: str,
    fallback: str = "",
) -> str:
    """Read a value from a tool-specific section, falling back to *fallback*."""
    if cfg.has_section(section) and cfg.has_option(section, key):
        return cfg.get(section, key)
    return fallback


def save_section(
    config_path: Path,
    section: str,
    values: dict[str, str],
) -> None:
    """Merge *values* into *section* of the config file and write it back.

    Preserves all other sections and keys.
    """
    parser = load_config(config_path)
    if not parser.has_section(section):
        parser.add_section(section)
    for key, val in values.items():
        parser.set(section, key, val)

    try:
        config_path.parent.mkdir(parents=True, exist_ok=True)
        with config_path.open("w", encoding="utf-8") as fh:
            fh.write(
                "# gtopt unified configuration file\n"
                "# Shared by all gtopt scripts (run_gtopt, gtopt_check_json,\n"
                "# gtopt_check_lp, gtopt_check_output, etc.)\n"
                "#\n"
                "# [global] section contains AI and color settings.\n"
                "# Per-tool sections override or add tool-specific keys.\n\n"
            )
            parser.write(fh)
    except OSError as exc:
        log.warning("cannot write config %s: %s", config_path, exc)


_TRUE = frozenset({"true", "1", "yes", "on"})
_FALSE = frozenset({"false", "0", "no", "off"})


def _conf_warn(section: str, key: str, value: str, what: str) -> None:
    log.warning(
        "%s: [%s] %s = %r is not a valid %s (ignored)",
        DEFAULT_CONFIG_PATH,
        section,
        key,
        value,
        what,
    )


def conf_bool(
    values: Mapping[str, str], key: str, default: bool, section: str = ""
) -> bool:
    """Boolean config value: true/false, yes/no, on/off, 1/0 (any case).

    Anything else is reported (one warning naming the section and key)
    and *default* is used, as gtopt does for its own ``[gtopt]`` keys."""
    raw = values.get(key)
    if raw is None or not str(raw).strip():
        return default
    low = str(raw).strip().lower()
    if low in _TRUE:
        return True
    if low in _FALSE:
        return False
    _conf_warn(section, key, str(raw), "boolean (true/false/yes/no/on/off/1/0)")
    return default


def conf_number(
    values: Mapping[str, str],
    key: str,
    default: _N,
    cast: Callable[[str], _N],
    section: str = "",
) -> _N:
    """Numeric config value through *cast* (``int`` / ``float``); a value
    that does not parse or is not finite is reported and *default* used."""
    raw = values.get(key)
    if raw is None or not str(raw).strip():
        return default
    try:
        value = cast(str(raw).strip())
    except (TypeError, ValueError):
        _conf_warn(section, key, str(raw), getattr(cast, "__name__", "number"))
        return default
    if isinstance(value, float) and not math.isfinite(value):
        _conf_warn(section, key, str(raw), "finite number")
        return default
    return value
