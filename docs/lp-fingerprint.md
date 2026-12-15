# LP Fingerprint — Structural Regression Check

The **LP Fingerprint** captures the structural identity of an LP
formulation — which types of variables and constraints exist — without
depending on element counts.  A system with 100 generators or 20 generators
produces the **same** structural fingerprint.

> **What it is not.**  The fingerprint is a *structural regression*
> fingerprint, not an integrity control.  It is the set of
> `(class, variable, context)` types, so it does not change when a cost, a
> bound or a coefficient changes, nor when a row or column of an existing
> type is added or removed.  Use it to detect formulation drift between
> gtopt versions; it does not prove that an LP file or a result was not
> altered.

This enables:

- **Regression detection**: verify that code changes do not accidentally add,
  remove, or rename LP variables or constraints.
- **Solver verification**: confirm that what GTOpt assembles internally matches
  what the LP solver actually sees in the generated LP file.
- **Golden reference comparison**: compare a new run against a known-good
  baseline to detect formulation drift.

---

## Quick Start

### Enable fingerprint output

```bash
gtopt system.json --set options.lp_fingerprint=true
```

Or in JSON:

```json
{
  "options": {
    "lp_fingerprint": true
  }
}
```

This writes a JSON file to the output directory:

```
output/lp_fingerprint_scene_0_phase_0.json
```

### Compare against a golden reference

```bash
python -m gtopt_check_fingerprint compare \
  --actual output/lp_fingerprint_scene_0_phase_0.json \
  --expected golden/lp_fingerprint_scene_0_phase_0.json
```

Output:

```
PASS: structural fingerprints match (a1b2c3d4e5f6...)
```

or on mismatch:

```
FAIL: structural fingerprints differ
  Actual:   a1b2c3d4...
  Expected: f6e5d4c3...

  Added columns (1):
    + Battery.energy (StageContext)

  Removed rows (1):
    - Generator.ramp_up (BlockContext)
```

---

## Architecture Overview

```mermaid
graph LR
    subgraph "gtopt (C++)"
        A[LP Assembly] --> B[SparseCol / SparseRow]
        B --> C[compute_lp_fingerprint]
        C --> D["fingerprint.json"]
    end

    subgraph "External Tool (Python)"
        E["problem.lp"] --> F[parse LP names]
        F --> G[compute_from_lp_file]
        G --> H["fingerprint.json"]
    end

    D -- compare --> I{Match?}
    H -- compare --> I
    I -- Yes --> J["PASS"]
    I -- No --> K["FAIL + diff"]
```

---

## How It Works

### Structural Template

The fingerprint extracts a **sorted, deduplicated set** of
`(class_name, variable_name, context_type)` triples from all LP columns and
rows.  Each triple identifies one *type* of variable or constraint:

| Field | Example | Meaning |
|-------|---------|---------|
| `class_name` | `Generator` | The element class |
| `variable_name` | `generation` | The variable or constraint name |
| `context_type` | `BlockContext` | The LP hierarchy level |

Context types correspond to the LP granularity:

| Context Type | Fields | Typical Use |
|-------------|--------|-------------|
| `StageContext` | scenario, stage | State variables (eini, efin, volumen) |
| `BlockContext` | scenario, stage, block | Dispatch variables (generation, flow, theta) |
| `BlockExContext` | scenario, stage, block, extra | Piecewise segments |
| `ScenePhaseContext` | scene, phase | SDDP alpha variables |
| `IterationContext` | scene, phase, iteration, extra | SDDP cuts |
| `ApertureContext` | scene, phase, aperture, extra | SDDP aperture cuts |

The extraction pipeline works as follows:

```mermaid
flowchart TD
    A["All LP Columns & Rows"] --> B["Extract (class, variable, context_type)"]
    B --> C["Sort & Deduplicate"]
    C --> D["Structural Template"]
    D --> E["SHA-256 Hash"]

    style A fill:#f0f0f0,stroke:#333
    style D fill:#d4edda,stroke:#28a745
    style E fill:#cce5ff,stroke:#004085
```

For example, a system with 50 generators and 10 batteries produces the same
template as one with 5 generators and 2 batteries — only the *types* matter:

```mermaid
graph LR
    subgraph "50 Generators + 10 Batteries"
        A1["Generator.generation (BlockContext)"]
        A2["Battery.volumen (StageContext)"]
        A3["...same template..."]
    end

    subgraph "5 Generators + 2 Batteries"
        B1["Generator.generation (BlockContext)"]
        B2["Battery.volumen (StageContext)"]
        B3["...same template..."]
    end

    A3 --> H["Same SHA-256 Hash"]
    B3 --> H
```

### Hash

A **SHA-256** hash is computed from the sorted template entries.  This single
64-character hex string is the primary comparison key.  Separate column-only
and row-only hashes allow targeted regression detection.

### Stats (Informational Only)

The fingerprint also includes per-class column/row counts as statistics.
These are **never used for comparison** — they provide context when reviewing
a fingerprint but do not affect the structural hash.

---

## JSON Output Format

```json
{
  "version": 1,
  "scene_uid": 0,
  "phase_uid": 0,
  "structural": {
    "columns": {
      "template": [
        {"class": "Battery", "variable": "volumen", "context_type": "StageContext"},
        {"class": "Bus", "variable": "theta", "context_type": "BlockContext"},
        {"class": "Generator", "variable": "generation", "context_type": "BlockContext"}
      ],
      "untracked_count": 0,
      "hash": "a1b2c3d4..."
    },
    "rows": {
      "template": [
        {"class": "Bus", "constraint": "balance", "context_type": "BlockContext"},
        {"class": "Generator", "constraint": "capacity", "context_type": "StageContext"}
      ],
      "untracked_count": 0,
      "hash": "f6e5d4c3..."
    },
    "hash": "0123456789abcdef..."
  },
  "stats": {
    "total_cols": 1234,
    "total_rows": 5678,
    "cols_by_class": {
      "Battery": 48,
      "Bus": 120,
      "Generator": 360
    },
    "rows_by_class": {
      "Bus": 120,
      "Generator": 480
    }
  }
}
```

### Key Fields

| Field | Section | Purpose |
|-------|---------|---------|
| `structural.hash` | structural | Primary comparison key (SHA-256) |
| `structural.columns.hash` | structural | Column-only hash |
| `structural.rows.hash` | structural | Row-only hash |
| `structural.*.untracked_count` | structural | Cols/rows without metadata (should be 0) |
| `stats.total_cols` | stats | Total column count (informational) |
| `stats.cols_by_class` | stats | Per-class breakdown (informational) |

---

## Two Verification Paths

```mermaid
flowchart TB
    subgraph path1 ["Path 1: Internal (C++)"]
        direction TB
        P1A["SparseCol / SparseRow\n(typed metadata)"] --> P1B["compute_lp_fingerprint()"]
        P1B --> P1C["fingerprint.json\n(authoritative)"]
    end

    subgraph path2 ["Path 2: External (Python)"]
        direction TB
        P2A["problem.lp\n(solver output)"] --> P2B["parse variable &\nconstraint names"]
        P2B --> P2C["reverse-parse\nclass_variable_uid_ctx"]
        P2C --> P2D["fingerprint.json\n(independent)"]
    end

    P1C -- "compare" --> V{"Hashes\nmatch?"}
    P2D -- "compare" --> V
    V -- Yes --> OK["LP solver sees exactly\nwhat gtopt modeled"]
    V -- No --> ERR["Discrepancy between\ninternal model and solver"]

    style path1 fill:#e8f4fd,stroke:#0366d6
    style path2 fill:#fff3cd,stroke:#856404
    style OK fill:#d4edda,stroke:#28a745
    style ERR fill:#f8d7da,stroke:#dc3545
```

### 1. Internal Fingerprint (inside GTOpt)

Computed during LP assembly from the structured metadata in `SparseCol` and
`SparseRow` objects — before the LP is flattened for the solver.  This is the
authoritative fingerprint because it uses the typed context information
directly.

Enable with `--set options.lp_fingerprint=true`.

### 2. External Verification Tool (Python)

A standalone tool that reads an LP file written by the solver and independently
computes the same fingerprint by reverse-parsing column and row names.
Columns are collected from every section of the LP file (objective,
constraints, bounds, integer sections) — writers omit default `[0, +inf)`
bounds, so the `Bounds` section alone misses most columns.

An LP label is `lowercase(class)_variable_uid_<context uids>`: it loses the
class name's case and carries only the number of context fields (both
`StageContext` and `ScenePhaseContext` have 2).  `verify` therefore
compares an LP file and a golden on `(lowercase class, variable, context
arity)`; a golden written by gtopt (`lp_fingerprint_*.json`) and one
computed from an LP file both work.  The LP must be written with names
(`--lp-file`); an LP without gtopt labels is an error.

```bash
# Compute fingerprint from an LP file (gtopt writes problem.lp.zst by
# default; .lp.zst, .lp.gz and plain .lp are all read directly)
python -m gtopt_check_fingerprint compute problem.lp.zst -o fingerprint.json

# Verify LP file against a golden fingerprint
python -m gtopt_check_fingerprint verify --lp-file problem.lp --golden golden.json

# Compare two fingerprint JSON files
python -m gtopt_check_fingerprint compare --actual actual.json --expected golden.json
```

This verifies that what GTOpt models is exactly what the LP solver sees.

---

## Integration with CI

```mermaid
flowchart LR
    subgraph "Setup (once)"
        S1["Run reference case\nlp_fingerprint: true"] --> S2["Store golden\nfingerprint.json"]
    end

    subgraph "CI Pipeline (every push)"
        C1["Build gtopt"] --> C2["Run same case\nlp_fingerprint: true"]
        C2 --> C3["Compare actual\nvs golden"]
        C3 -- match --> C4["Pass"]
        C3 -- mismatch --> C5["Fail + diff report"]
    end

    S2 -. "golden reference" .-> C3

    style C4 fill:#d4edda,stroke:#28a745
    style C5 fill:#f8d7da,stroke:#dc3545
```

1. Run the reference case with `lp_fingerprint: true`
2. Store the output JSON as a golden reference
3. In CI, run the same case and compare fingerprints:

```bash
python -m gtopt_check_fingerprint compare \
  --actual output/lp_fingerprint_scene_0_phase_0.json \
  --expected golden/lp_fingerprint_scene_0_phase_0.json
```

Exit code 0 = match, 1 = mismatch, 2 = error.  The checker never
trusts a stored hash: it recomputes every hash from the templates and
rejects (exit 2) a file whose hash is empty (the run did not compute the
fingerprint), whose template is empty, or whose stored hashes do not match
its templates (an edited or corrupt file).

### Committed goldens

`integration_test/fingerprints/` holds the goldens of a fixed case list
(`cases.json`: `ieee_4b_ori`, `ieee_9b`, `ieee_14b`, `c0`, `bat_4b_24`,
the SDDP case `sddp_hydro_3phase` and the unit-commitment case
`uc_small`), one file per (scene, phase), built with `gtopt --lp-only`
(no solve, so no solver dependence; `uc_small` passes `--solver highs`
only because a problem with integer columns needs a MIP-capable backend
to be built at all; its goldens match a CPLEX build too):

| Level | Where | Checks |
|-------|-------|--------|
| 1 | CTest `fingerprint_golden_<case>` (label `fingerprint`) | structural template of every cell |
| 2 | nightly full run, cases listed under `level2` | also the value digests; a mismatch prints `values-diff`, naming the class and element that changed |

A missing or extra (scene, phase) cell fails too.  After an intended
formulation or data change, regenerate with one command and commit the
goldens with the change:

```bash
python tools/fingerprint_goldens.py update [CASE ...] [--level 2] [--gtopt BIN]
python tools/fingerprint_goldens.py check  [CASE ...] [--level 2]
```

---

## Where Fingerprinting Fits in the LP Pipeline

```mermaid
flowchart TD
    A["Planning JSON\n(input files)"] --> B["Build element LPs\n(generator_lp, bus_lp, ...)"]
    B --> C["LinearProblem\n(SparseCol + SparseRow)"]
    C --> D["compute_lp_fingerprint()"]
    C --> E["flatten()"]
    D --> F["LpFingerprint\n(template + hash)"]
    E --> G["FlatLinearProblem\n(solver-ready arrays)"]
    G --> H["LP Solver\n(CLP / HiGHS / CPLEX)"]
    H --> I["Solution"]
    F --> J["write_lp_fingerprint()\n→ fingerprint.json"]
    H -.-> K["write_lp()\n→ problem.lp"]

    style D fill:#cce5ff,stroke:#004085
    style F fill:#cce5ff,stroke:#004085
    style J fill:#cce5ff,stroke:#004085
```

---

## Fingerprint levels (v2)

`options.integrity_options.fingerprint_level` deepens the fingerprint
(level 1 is the structural template described above, unchanged):

| Level | Adds to `lp_fingerprint_*.json` |
|---|---|
| 2 | `"version": 2`, `incidence` (nonzeros per row class x column class) and `values`: per class and element uid, SHA-256 digests of the values (bounds, costs, coefficients, RHS), `exact` (IEEE bits) and `rounded` (12 significant digits), Merkle class nodes and roots |
| 3 | `flat.sha256`: exact hash of the flat LP handed to the solver |

```bash
gtopt_check_fingerprint values-check lp_fingerprint_scene_1_phase_1.json
gtopt_check_fingerprint values-diff runA/lp_fingerprint_scene_1_phase_1.json \
    runB/lp_fingerprint_scene_1_phase_1.json        # names the changed element
```

The run manifest that records these hashes per run:
[IntegrityOptions](planning-options.md#integrityoptions-fields).

## Untracked Entries

An `untracked_count > 0` signals that some LP columns or rows were added
without proper metadata (`class_name` or `context`).  This is a code quality
signal — all LP entries should be traceable to the original formulation.

---

## Comparison Semantics

```mermaid
flowchart TD
    A["Load actual.json\n& expected.json"] --> B{"structural.hash\nequal?"}
    B -- Yes --> C["PASS\n(exit 0)"]
    B -- No --> D["Diff col_template\n& row_template"]
    D --> E["Report added /\nremoved entries"]
    E --> F["FAIL\n(exit 1)"]

    G["stats section"] -. "ignored\n(informational only)" .-> A

    style C fill:#d4edda,stroke:#28a745
    style F fill:#f8d7da,stroke:#dc3545
    style G fill:#f0f0f0,stroke:#999,stroke-dasharray: 5 5
```

When comparing two fingerprints:

- **Only the `structural` section is compared** — the `stats` section is
  completely ignored
- Element counts can vary freely (100 generators vs 20) without affecting
  the comparison
- A change in context type (e.g., `BlockContext` → `StageContext`) for the
  same variable is detected as a structural change
- The comparison tool reports exactly which entries were added or removed
