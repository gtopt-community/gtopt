# Reactive and system-strength reserve

A DC (Kirchhoff) expansion plan says nothing about voltage support or
grid strength.  Operators close that gap with *requirements* the
schedule must meet — reactive reserve per voltage-control zone, a
minimum fault level (short-circuit MVA) at nodes with inverter-based
resources — and gtopt models both as extra quantities of a
[`ReserveZone`](../input-data.md) served by its
`ReserveProvision`s (generators, synchronous condensers, capacitor
banks, grid-forming batteries).  The requirements can be given as data
or calibrated from the AC check
([monolithic §4.6](monolithic.md)); the LP rows are in
[formulation §5.9](../formulation/mathematical-formulation.md).

## Why requirements, not AC rows

- **Zonal reactive reserve.**  Voltage stability is local; a
  requirement $\sum_k w_k q_k \ge Q_z$ over the devices of a zone with
  effectiveness factors from Q–V sensitivities is the standard planning
  proxy [1, 2, 5].  The *effective* reactive reserve of Capitanescu [2]
  weights each source by how much of its reserve actually reaches the
  critical bus — the `reactive_factor` that the calibration sets from
  $B''^{-1}$.
- **Virtual SVC sizing.**  Holding the weakest bus at $V_{min}$ with an
  unlimited Q source and measuring its output is the classic
  reactive-margin / VAr-planning test [1, 5]; it gives the exact
  deficit of a block (a 2-bus case reproduces
  $Q_c = Q_L - V_{min}(1 - V_{min})/X$).  Raising the requirement to
  the provided reserve plus that deficit, never lowering it, makes the
  LP-AC loop monotone.
- **System strength.**  The fault level at an IBR node falls as
  synchronous machines are displaced; AEMO's system-strength framework
  [4] sets a minimum fault level and an SCR-based requirement that
  synchronous machines, condensers or grid-forming inverters must meet.
  Chu & Teng [3] linearise the short-circuit current in the online
  status of each machine by Z-bus superposition, which is exactly the
  coefficient
  $`c_{k,g} = \lvert Z_{kg}\rvert/(\lvert Z_{kk}\rvert x''_{d,g})`$ per MVA online that the calibration writes.  Inertia /
  frequency constraints with the same commitment-linear structure are
  in Badesa, Teng & Strbac [6] (the InertiaZone model).

## Validation

| Feature | Case | External reference | Reference result | gtopt |
|---|---|---|---|---|
| Reactive requirement sizing (virtual SVC, exact) | 2-bus analytic (`test_reserve_ac_support.cpp`) | closed form $Q_c V_{min}^2 = Q_L - V_{min}(1-V_{min})/X$ | 12.5 MVAr, $V_2$ = 0.95 | 12.5 MVAr, $V_2$ = 0.95 (exact, one pass) |
| Reactive planning on a TEP plan | [`ac_reactive_garver_rr2009`](../../cases/ac_reactive_garver_rr2009/README.md) | Rahmani & Rashidinejad 2009 [7], Test-2: Garver base topology + (2-6), (3-5), (4-6)×2 | 43.7 MVAr at buses 2 and 4; VAr cost 13 310 \$ | 33.0 MVAr at bus 5 (one bank); VAr cost 9 898 \$; $V_{min}$ 0.973; AC losses 14.3 MW (paper 13.9 MW); converges in 1 pass with `ac_check_calibrate_slack_q`. Less VAr than the paper: one site, and no fixed cost per site |
| DC plan is not AC feasible | same | Zhang, Heydt, Vittal, Mittelmann 2012 [8], Table VI | DC 110 M\$ plan: not AC feasible | not AC feasible within the Q limits: Newton converges ($V_{min}$ 0.961) but the slack g1 needs 71 MVAr > its 48 MVAr limit; feasible once the VAr above is built |
| Fault level from the Z-bus (system strength coefficients) | `tools/fault_level_vs_pandapower.py` on WSCC 9-bus and Garver 6-bus | pandapower IEC 60909 short circuit (corrections neutralised) | per-bus $S''_k$ | identical: max relative difference 3.7e-10 over the 15 buses |
| SCR requirement, condenser vs grid-forming BESS | 3-bus (`test_reserve_ac_support.cpp`) | hand calculation | condenser 20 MVA / BESS 66.7 MVA | exact |

No external case with reproducible numbers exists for the fault-level
*requirement* itself: Chu & Teng [3] report SCC-constrained UC results
(e.g. Table II, IEEE-30: 4.13 → 5.49 p.u. minimum SCC and 10.6 → 21.0
k£/h for a 5 p.u. limit) on a modified IEEE-30 whose unit data,
frequency constraints and wind scenarios are not published, so the
cost figures cannot be reproduced.  The Z-bus coefficients they
linearise (their eq. (18)) are the ones gtopt computes, which the
pandapower comparison checks on two literature networks.  The
reactive-planning comparison is approximate: the paper's VAr sources
are continuous Q injections sized by an AC OPF with free generator
voltages, gtopt's are capacitor banks ($Q = q V^2$) at the paper's
operating point (dispatch and set-points of its Fig. 5); the resistance
($r = x/4$) is assumed.

## Limits

The requirements are a *proxy* of AC feasibility, sized at one
operating point per block: a plan that meets them can still have AC
issues elsewhere (the next AC check reports them and the next pass
raises the requirement).  The fault-level coefficients are first
order, around the full fleet of provisions.  An exact alternative is
AC-feasibility Benders cuts from an AC-OPF subproblem (not
implemented).

## References

1. X. Zhang, G. T. Heydt, V. Vittal, J. Quintero, "A reactive power
   planning framework considering voltage stability", IEEE Trans. Power
   Syst. 28(3), 2013.  doi:10.1109/TPWRS.2013.2250318
2. F. Capitanescu, "Assessing reactive power reserves with respect to
   operating constraints and voltage stability", IEEE Trans. Power
   Syst. 26(4), 2011.  doi:10.1109/TPWRS.2011.2109741
3. Z. Chu, F. Teng, "Short circuit current constrained UC in high IBG
   penetrated power systems", arXiv:2101.04918, 2021.
4. AEMO, *System Strength Requirements Methodology*, v2.0, 2022.
5. NERC, *Reliability Guideline: Reactive Power Planning*, 2016.
6. L. Badesa, F. Teng, G. Strbac, "Simultaneous scheduling of multiple
   frequency services in stochastic unit commitment", IEEE Trans. Power
   Syst. 34(5), 2019.  doi:10.1109/TPWRS.2019.2905037
7. M. Rahmani, M. Rashidinejad, "A combinatorial approach for
   transmission expansion & reactive power planning", IEEE Bucharest
   PowerTech, 2009 (<https://ewh.ieee.org/conf/powertech/2009/papers/749.pdf>).
8. H. Zhang, G. T. Heydt, V. Vittal, H. D. Mittelmann, "Transmission
   expansion planning using an AC model: formulations and possible
   relaxations", IEEE PES General Meeting, 2012
   (<https://optimization-online.org/wp-content/uploads/2013/01/3722.pdf>).
9. R. Romero, A. Monticelli, A. Garcia, S. Haffner, "Test systems and
   mathematical models for transmission network expansion planning",
   IEE Proc. Gener. Transm. Distrib. 149(1), 2002.
