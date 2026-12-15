# gas_dewolf_belgium_fixed — Belgian network, published flows and pressures

## Source

B. Bakhouya and D. De Wolf, "Solving the gas transmission problem with
consideration of the compressors", Université du Littoral Côte
d'Opale / IESEG, open copy on ORBi (ULiège),
<https://orbi.uliege.be/bitstream/2268/13239/1/compressors.pdf>,
Tables 2–5 (optimal flows, supplies, pressures, compressor ratios on
the De Wolf & Smeers network).  Network data as in
[`../gas_dewolf_belgium`](../gas_dewolf_belgium/README.md).  Only the
numeric tables are used, with citation.

## Model

Same network as `gas_dewolf_belgium`, with:

- the supplies and demands of Table 3 fixed (Zeebrugge 11.594, Dudzele
  8.400, Loenhout 4.800, Voeren 20.344, Anderlues 1.200, Péronnes
  0.960 Mm³/d; Liège 6.365 and 1 Mm³/d kept at Voeren, as printed);
- Voeren at 50 bar (its Table 5 bound);
- the paper's objective (minimum compressor power) replaced by its
  linear surrogate: a squared-pressure cost on each station,
  `+w f_c` on the discharge and `−w f_c` on the suction node
  (`w = 1e-6` \$/(bar²·h) per Mm³/d of station flow).  Any objective
  increasing in the ratios gives the same point here: the flows are
  fixed by the tree and each station runs at its smallest feasible
  ratio.

## Results (HiGHS; CPLEX identical)

Flows: the Table 3 supplies give exactly the Table 2 flows (tree), and
gtopt reproduces them (difference < 1e-3 Mm³/d).

Pressures [bar], max |gtopt − exact Weymouth of the published flows|
< 2e-3 bar:

| Node | Published | gtopt | Difference |
|------|-----------|-------|------------|
| Zeebrugge | 56.710 | 56.766 | +0.056 |
| Gent | 54.053 | 54.088 | +0.035 |
| Berneau (suction) | 49.579 | 49.585 | +0.006 |
| Berneau_out | 57.820 | 57.478 | −0.342 |
| Liège | 56.126 | 56.021 | −0.105 |
| Péronnes | 52.982 | 53.008 | +0.026 |
| Blaregnies | 50.000 | 50.000 | 0 (floor) |
| Sinsin (suction) | 47.300 | 47.276 | −0.024 |
| Sinsin_out | 58.726 | 58.938 | +0.212 |
| Arlon | 27.520 | 27.542 | +0.022 |
| Pétange | 25.000 | 25.000 | 0 (floor) |

Compression ratio: Berneau 1.159 (published 1.166), Sinsin 1.247
(published 1.242).  Same binding bounds as the published solution
(Voeren 50, Blaregnies 50, Pétange 25 bar).

19 of 22 pressures agree within 0.06 bar.  The three larger
differences are in the source: the published pressure drops imply a
pipe constant 17–18 % larger on Berneau–Liège and Liège–Warnand (the
890 + 395 mm parallel pairs) and 0.9 % smaller on Wanze–Sinsin–Arlon
than the De Wolf & Smeers formula gives, while every other arc matches
it to rounding.  gtopt follows the paper's data; the exact-Weymouth
reference computed from that data (`expected.json`, `fixed_exact`) is
matched to 2e-3 bar.

Objective 92.777024 = fixed supply cost 92.32104 + surrogate
0.455984 (golden `output/solution.csv`; pressures, flows and ratios are
also goldens).
