# tie_double_4b — double zero-impedance tie 
Four buses.  `tap_c1` and `tap_c2` are joined by two parallel
zero-impedance ties (`reactance` 0, 9,999 MW each), as the TAP BATUCO
C1–C2 double tie of the Santiago case.  `b1` (20 $/MWh) feeds `tap_c1`;
`b4` (60 $/MWh) is reached over two regular lines, so the tie group sits
in a loop.  Three blocks with growing load at `tap_c2`.

Before `model_options.tie_cycle_mode = split` (default) the two ties
admitted a free circulation: the solver could report e.g. +9,999 and
-9,849 MW.  With `split` each tie carries half of the transfer
(`Line/flow_sol.csv`); objective and LMPs are the same as under `keep`.

Run: `gtopt tie_double_4b.json --solver highs --output-directory out`.
Golden: HiGHS.
