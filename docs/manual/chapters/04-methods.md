# Solution methods

gtopt solves a planning case with one of three methods, chosen with
`options.method`: `monolithic` (one LP or MIP per scene and phase),
`sddp` (stochastic dual dynamic programming over the phases) and
`cascade` (a sequence of SDDP levels from a coarse to the full model,
each warm-started from the previous one).  The last section describes
the LP and MIP solver plugins and how to choose among them.
