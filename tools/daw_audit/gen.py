# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
"""Generate the daw audit case matrix (wrong type x member x key order, truncations)."""

import os

out = "cases"
os.makedirs(out, exist_ok=True)
base = [
    ("uid", "1"),
    ("name", '"n"'),
    ("on", '"o"'),
    ("x", "2.5"),
    ("ox", "3.5"),
    ("b", "true"),
    ("ob", "false"),
    ("id", "7"),
    ("sched", "4.5"),
    ("raw", '"r"'),
    ("oi", "9"),
]
vals = [
    r"8760",
    r"-0",
    r"1e400",
    r"-1e400",
    r"1e-400",
    r"4.9e-324",
    r"2147483648",
    r"-2147483649",
    r"4294967296",
    r"99999999999999999999",
    r"12345678901234567890123.5",
    r"1.5",
    r"1e2",
    r"+1",
    r"01",
    r"-",
    r"1.",
    r".5",
    r"1e",
    r"1e+",
    r"NaN",
    r"Infinity",
    r"-Infinity",
    r'"8760"',
    r'"12abc"',
    r'"1.5x"',
    r'"true"',
    r'"false"',
    r'"tx"',
    r'"fx"',
    r'"null"',
    r'"abc"',
    r'"a\"b"',
    r'"A"',
    r'"\ud800"',
    r'"\udc00x"',
    r'"😀"',
    r'"\x"',
    r'"\u12"',
    r'"\u12G4"',
    r'""',
    r'"Inf"',
    r'"Infinity"',
    r'"-Infinity"',
    r'"NaN"',
    r'"1e400"',
    r"true",
    r"false",
    r"null",
    r"tru",
    r"nul",
    r"fals",
    r"tXYZ",
    r"nXYZ",
    r"fXYZW",
    r"[]",
    r"[1,2]",
    r"[[1]]",
    r'["a"]',
    r"[true]",
    r"{}",
    r'{"a":1}',
    r'"a\\"',
    r'"é"',
    r'"\u0000z"',
]
n = 0
for k, _ in base:
    for vi, v in enumerate(vals):
        for order in ("in", "first"):
            mem = [(kk, v if kk == k else vv) for kk, vv in base]
            if order == "first":
                mem = [(k, v)] + [m for m in mem if m[0] != k]
            doc = "{" + ", ".join(f'"{kk}": {vv}' for kk, vv in mem) + "}"
            with open(f"{out}/{k}-{vi:02d}-{order}.json", "w") as f:
                f.write(doc)
            n += 1
# truncations of the valid doc and of an out-of-order doc
docs = {
    "valid": "{" + ", ".join(f'"{kk}": {vv}' for kk, vv in base) + "}",
    "ooo": "{" + ", ".join(f'"{kk}": {vv}' for kk, vv in reversed(base)) + "}",
}
for name, d in docs.items():
    for i in range(1, len(d)):
        with open(f"{out}/trunc-{name}-{i:03d}.json", "w") as f:
            f.write(d[:i])
        n += 1
print(n)
