# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#
# AC-OPF (and lossless DC-OPF) reference LMPs of case300_lmp.m
# (make_case.py): PowerModels (polar AC, MATPOWER pi model) + Ipopt.
# Writes acopf_lmp.csv: bus, lmp_ac, lmp_dc [$/MWh], and the AC
# objective, losses and voltage range on stdout.
#
#   julia --project=<env with PowerModels, Ipopt> acopf_reference.jl \
#         case300_lmp.m acopf_lmp.csv
using PowerModels, Ipopt, Printf

PowerModels.silence()
mfile = length(ARGS) >= 1 ? ARGS[1] : "case300_lmp.m"
out = length(ARGS) >= 2 ? ARGS[2] : "acopf_lmp.csv"
data = PowerModels.parse_file(mfile)
base = data["baseMVA"]
ipopt = optimizer_with_attributes(Ipopt.Optimizer, "print_level" => 0,
                                  "tol" => 1e-9)
setting = Dict("output" => Dict("duals" => true))
ac = solve_ac_opf(data, ipopt; setting=setting)
dc = solve_dc_opf(data, ipopt; setting=setting)
println("AC-OPF: ", ac["termination_status"], " obj ", ac["objective"])
println("DC-OPF: ", dc["termination_status"], " obj ", dc["objective"])
pg = sum(g["pg"] for g in values(ac["solution"]["gen"])) * base
pd = sum(l["pd"] for l in values(data["load"])) * base
vm = [b["vm"] for b in values(ac["solution"]["bus"])]
@printf("AC losses %.3f MW (%.2f %% of %.1f MW), V %.4f-%.4f\n",
        pg - pd, 100 * (pg - pd) / pd, pd, minimum(vm), maximum(vm))
open(out, "w") do f
    println(f, "bus,lmp_ac,lmp_dc")
    for (id, b) in sort(collect(ac["solution"]["bus"]); by=x -> parse(Int, x[1]))
        # KCL duals are per p.u. of power (and negative for a cost)
        lac = -b["lam_kcl_r"] / base
        ldc = -dc["solution"]["bus"][id]["lam_kcl_r"] / base
        @printf(f, "%s,%.6f,%.6f\n", id, lac, ldc)
    end
end
