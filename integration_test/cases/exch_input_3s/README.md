# exch_input_3s — scene exchangeability decided from the input

Three-phase hydro-thermal case (the SDDP.jl hydro-thermal example of
`test_cut_oracle_one_phi.cpp`, one stage and one block per phase) with
three scenes of different inflows (0, 3, 10 in stages 1–2; 5 in stage 3)
and the same three backward apertures in every phase.

- `exch_input_3s.json`: every phase t >= 1 draws the common apertures, so
  the scenes share the same future.  The input check
  (`exchangeability_check = input`, the default) puts them in one
  `Scene.exchange_group`, `cut_sharing_mode = one_phi` is accepted and the
  cut oracle (`cut_audit_oracle = full`) finds no invalid shared cut.
- `exch_input_3s_bad.json`: phase 3 is a deshielo phase
  (`Phase.hydro_dependent`: the apertures keep each scene's own inflow)
  and scene 3's stage-3 inflow is 9 instead of 5.  The input check splits
  the scenes into two groups; `one_phi` is kept as requested (an
  approximation, PLP-like) with a validation warning naming the field,
  the scenes and the phase.
  Under `exchangeable` the case is accepted with groups `0 0 1`.

Registered in `integration_test/CMakeLists.txt` as `cli_exch_input_3s_*`
.