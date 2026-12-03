# Checks and diagnostics

gtopt and its tools check a case before, during and after the solve.
`run_gtopt` wraps a run with pre-flight checks of the input and a final
validation of the output; `gtopt_check_json` and `gtopt_check_pampl`
check the input files, `gtopt_check_lp` diagnoses an infeasible or
unbounded LP (with a solver time budget, presolve and threads of its
own), `gtopt_check_output` analyses a solution (load shedding, negative
prices, loss arbitrage, battery simultaneity and more, each with an
OK / WARN status), and `gtopt_check_solvers` validates the installed
solver plugins.  LP fingerprints detect changes of the formulation
between two runs.
