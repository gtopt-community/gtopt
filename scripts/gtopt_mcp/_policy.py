# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""What the server may touch: allowed roots, capabilities and size caps.

Every path a client sends goes through :meth:`Policy.resolve`:

* relative paths are taken relative to each root in turn;
* ``..`` components, ``~``, control characters and empty paths are
  refused outright;
* the path is resolved with symlinks followed and must stay inside a
  root afterwards, so a symlink cannot lead out of the allowlist.

Write targets must be inside a *writable* root (``--root``); the example
roots (``--examples``, the bundled ``cases/``) are read-only.

:meth:`Policy.check_tree` walks a directory before a tool reads or copies
it: every symlink inside it must also resolve inside a root, and the
total size is capped.  :meth:`Policy.check_planning_paths` applies the
same rule to the path-like strings of a planning JSON
(``input_directory``, ``*_file`` options, file-backed schedules), so a
case cannot make a tool read outside the roots either.
"""

from __future__ import annotations

import json
import os
import re
from collections.abc import Iterable, Iterator
from dataclasses import dataclass
from pathlib import Path, PurePosixPath, PureWindowsPath
from typing import Any

from gtopt_shared.json_input import load_json

MIB = 1024 * 1024
#: Largest planning JSON read (also every other JSON file the tools read).
DEFAULT_MAX_JSON_BYTES = 64 * MIB
#: Largest directory tree a tool reads (results) or copies (derive_case).
DEFAULT_MAX_TREE_BYTES = 2048 * MIB
#: Most files in a tree a tool reads or copies.
DEFAULT_MAX_TREE_FILES = 200_000
#: Largest document served as a resource.
DEFAULT_MAX_DOC_BYTES = 4 * MIB

_CONTROL = re.compile(r"[\x00-\x1f\x7f]")
#: Planning keys whose string values are paths, whatever they contain.
_PATH_KEY = re.compile(r"(directory|_dir$|_dirs$|file|path)", re.IGNORECASE)
#: Planning keys holding prose, never read as paths.
_FREE_TEXT_KEYS = frozenset({"description", "comment", "comments", "note", "notes"})


class PolicyError(ValueError):
    """A request the server refuses (outside the roots, capability off, cap)."""


def _has_dotdot(path: str) -> bool:
    parts = list(PurePosixPath(path).parts) + list(PureWindowsPath(path).parts)
    return ".." in parts


def _inside(path: Path, roots: Iterable[Path]) -> bool:
    return any(path == root or path.is_relative_to(root) for root in roots)


def _real_root(path: str | os.PathLike[str], what: str) -> Path:
    root = Path(path).expanduser()
    try:
        real = root.resolve(strict=True)
    except OSError as exc:
        raise PolicyError(f"{what} {str(path)!r} does not exist") from exc
    if not real.is_dir():
        raise PolicyError(f"{what} {str(path)!r} is not a directory")
    if real == Path(real.anchor):
        raise PolicyError(f"{what} {str(path)!r}: a filesystem root is not allowed")
    return real


def _dedupe(paths: Iterable[Path]) -> tuple[Path, ...]:
    out: list[Path] = []
    for p in paths:
        if p not in out:
            out.append(p)
    return tuple(out)


@dataclass(frozen=True)
class Policy:
    """Allowed roots plus the capabilities the operator turned on."""

    roots: tuple[Path, ...]
    example_roots: tuple[Path, ...] = ()
    allow_run: bool = False
    allow_network: bool = False
    max_jobs: int = 1
    max_json_bytes: int = DEFAULT_MAX_JSON_BYTES
    max_tree_bytes: int = DEFAULT_MAX_TREE_BYTES
    max_tree_files: int = DEFAULT_MAX_TREE_FILES
    max_doc_bytes: int = DEFAULT_MAX_DOC_BYTES

    @classmethod
    def create(
        cls,
        roots: Iterable[str | os.PathLike[str]],
        example_roots: Iterable[str | os.PathLike[str]] = (),
        **options: Any,
    ) -> Policy:
        """Build a policy from user-given roots (resolved, must exist)."""
        real = _dedupe(_real_root(r, "--root") for r in roots)
        if not real:
            raise PolicyError("give at least one --root directory")
        examples = _dedupe(
            p
            for p in (_real_root(r, "examples dir") for r in example_roots)
            if p not in real
        )
        if int(options.get("max_jobs", 1)) < 1:
            raise PolicyError("--max-jobs must be >= 1")
        return cls(roots=real, example_roots=examples, **options)

    @property
    def read_roots(self) -> tuple[Path, ...]:
        """Roots a read-only tool may look into."""
        return self.roots + self.example_roots

    # -- capabilities -----------------------------------------------------

    def require_run(self, tool: str) -> None:
        """Refuse a tool that writes files or runs gtopt without --allow-run."""
        if not self.allow_run:
            raise PolicyError(
                f"{tool} writes files or runs gtopt: start gtopt-mcp with "
                "--allow-run to enable it"
            )

    def require_network(self, tool: str) -> None:
        """Refuse a tool that reaches the network without --allow-network."""
        if not self.allow_network:
            raise PolicyError(
                f"{tool} downloads from the network: start gtopt-mcp with "
                "--allow-network to enable it"
            )

    # -- paths ------------------------------------------------------------

    def resolve(
        self, path: str, *, write: bool = False, must_exist: bool = True
    ) -> Path:
        """Return the real path of *path*, refusing anything outside the roots."""
        if not isinstance(path, str) or not path.strip():
            raise PolicyError("empty path")
        if _CONTROL.search(path):
            raise PolicyError("path holds control characters")
        if path.startswith("~"):
            raise PolicyError("'~' is not expanded: give a path inside a root")
        if _has_dotdot(path):
            raise PolicyError(f"{path!r}: '..' is not allowed in paths")
        roots = self.roots if write else self.read_roots
        kind = "writable root" if write else "allowed root"
        raw = Path(path)
        candidates = [raw] if raw.is_absolute() else [root / raw for root in roots]
        escaped = False
        for cand in candidates:
            try:
                real = cand.resolve(strict=must_exist)
            except OSError:
                continue
            if _inside(real, roots):
                return real
            escaped = True
        if escaped:
            raise PolicyError(
                f"{path!r} is not inside any {kind} ({self._names(roots)})"
            )
        raise PolicyError(f"{path!r} not found under the {kind}s")

    @staticmethod
    def _names(roots: Iterable[Path]) -> str:
        return ", ".join(str(r) for r in roots)

    def is_writable(self, path: Path) -> bool:
        """Whether a resolved *path* lies in a writable root."""
        return _inside(path.resolve(), self.roots)

    def default_root(self) -> Path:
        """The first writable root (default for relative destinations)."""
        return self.roots[0]

    # -- trees ------------------------------------------------------------

    def _iter_tree(self, top: Path) -> Iterator[tuple[Path, bool]]:
        """Yield ``(path, is_symlink)`` for every entry below *top*."""
        for dirpath, dirnames, filenames in os.walk(top, followlinks=False):
            base = Path(dirpath)
            for name in dirnames + filenames:
                full = base / name
                yield full, full.is_symlink()

    def check_tree(
        self, top: Path, *, max_bytes: int | None = None, what: str = "directory"
    ) -> int:
        """Check symlinks and size of the tree at *top*; return its bytes."""
        cap = self.max_tree_bytes if max_bytes is None else max_bytes
        if not top.is_dir():
            return self._check_file(top, cap, what)
        total = files = 0
        roots = self.read_roots
        for full, is_link in self._iter_tree(top):
            if is_link:
                target = full.resolve()
                if not _inside(target, roots):
                    raise PolicyError(
                        f"{what}: symlink {full.relative_to(top)} points outside "
                        "the allowed roots"
                    )
                if target.is_dir():
                    raise PolicyError(
                        f"{what}: directory symlink {full.relative_to(top)} "
                        "is not supported"
                    )
            if full.is_file():
                files += 1
                total += full.stat().st_size
                if total > cap or files > self.max_tree_files:
                    raise PolicyError(
                        f"{what} {top.name} exceeds the size cap "
                        f"({cap // MIB} MiB / {self.max_tree_files} files)"
                    )
        return total

    @staticmethod
    def _check_file(path: Path, cap: int, what: str) -> int:
        size = path.stat().st_size
        if size > cap:
            raise PolicyError(
                f"{what} {path.name} is {size // MIB} MiB, above the "
                f"{cap // MIB} MiB cap"
            )
        return size

    # -- bounded reads ----------------------------------------------------

    def read_json(self, path: Path, *, what: str = "JSON file") -> Any:
        """Parse a JSON file of at most ``max_json_bytes``."""
        self._check_file(path, self.max_json_bytes, what)
        try:
            # A .json.gz / .json.zst is decompressed in memory; the cap also
            # bounds the decompressed size (no decompression bomb).
            return load_json(path, max_bytes=self.max_json_bytes)
        except json.JSONDecodeError as exc:
            raise PolicyError(f"{path.name}: invalid JSON: {exc}") from exc
        except ValueError as exc:
            raise PolicyError(f"{what} {exc}") from exc

    def read_text(self, path: Path, *, max_bytes: int | None = None) -> str:
        """Read a text file of at most *max_bytes* (default ``max_doc_bytes``)."""
        cap = self.max_doc_bytes if max_bytes is None else max_bytes
        self._check_file(path, cap, "file")
        return path.read_text(encoding="utf-8", errors="replace")

    # -- planning ---------------------------------------------------------

    def check_planning_paths(self, planning: Any, case_dir: Path) -> None:
        """Every path-like string of *planning* must resolve inside a root.

        A string is path-like when its key names a directory / file / path
        or when it holds a path separator; it is taken relative to
        *case_dir* unless absolute.
        """
        roots = self.read_roots
        for key, value in _strings(planning):
            if key in _FREE_TEXT_KEYS:
                continue
            if not (_PATH_KEY.search(key) or "/" in value or "\\" in value):
                continue
            if "\x00" in value:
                raise PolicyError(f"planning field {key!r} holds a NUL byte")
            if not value:
                continue
            cand = Path(value) if Path(value).is_absolute() else case_dir / value
            if not _inside(cand.resolve(), roots):
                raise PolicyError(
                    f"planning field {key!r} = {value!r} points outside the "
                    "allowed roots"
                )


def _strings(node: Any, key: str = "") -> Iterator[tuple[str, str]]:
    """Yield ``(key, value)`` for every string in a JSON tree."""
    if isinstance(node, dict):
        for k, v in node.items():
            yield from _strings(v, str(k))
    elif isinstance(node, list):
        for item in node:
            yield from _strings(item, key)
    elif isinstance(node, str):
        yield key, node
