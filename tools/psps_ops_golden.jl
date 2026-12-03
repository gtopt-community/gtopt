#!/usr/bin/env julia
# PowerModelsWildfire.jl oracle for tools/psps_ops_benchmark.py.
#
# Solves the optimal power shutoff (Rhodes, Ntaimo, Roald, IEEE TPWRS
# 2021) of the PowerModelsWildfire test networks with the reference
# implementation (`run_ops`, DCPPowerModel, HiGHS: the setup of
# PowerModelsWildfire's own test/ops.jl) and dumps, per case and risk
# weight, the objective, `calc_total_risk`, `calc_load` (after
# `update_data!`, as the published tests read it), the served fraction of
# every load and the branch / generator / bus statuses as JSON.
#
# Usage: Julia 1.10 LTS (Julia >= 1.13 cannot precompile Memento 1.4,
# which PowerModelsRestoration needs) and an environment pinned to the
# package versions PowerModelsWildfire.jl b6ea428f (see
# psps_ops_benchmark.py PINNED_SHA) was released against: PowerModels
# 0.21.1, PowerModelsRestoration 0.9.0, InfrastructureModels 0.7.8,
# Memento 1.4.1, JuMP 1.21.1, MathOptInterface 1.29.0, HiGHS.jl 1.9.0,
# JSON 0.21.4.
#   juliaup add 1.10
#   julia +1.10 -e 'import Pkg; Pkg.activate("<env>");
#       Pkg.add([Pkg.PackageSpec(name="PowerModels", version=v"0.21.1"),
#                Pkg.PackageSpec(name="PowerModelsRestoration", version=v"0.9.0"),
#                ...]);  # the versions above, then Pkg.pin
#       Pkg.develop(path="<PowerModelsWildfire.jl checkout>")'
#   julia +1.10 --project=<env> tools/psps_ops_golden.jl \
#       <PowerModelsWildfire.jl>/test/networks <output_golden.json> \
#       [alpha ...]
#
# Known quirk (Julia 1.10, pinned versions): PowerModelsRestoration 0.9.0
# redefines PowerModels.constraint_power_magnitude_sqr_on_off, so its
# precompilation fails with "Method overwriting is not permitted during
# Module precompilation"; Julia then loads it without precompilation and
# the run completes normally (only slower to start).  The goldens are
# unaffected.
#
# Without alphas each network is solved at its own `risk_weight`
# (default 0.5), as in test/ops.jl.

VERSION < v"1.13" || @warn "Julia $VERSION: Memento 1.4 does not precompile on >= 1.13; use julia +1.10"

using PowerModels
using PowerModelsWildfire
using HiGHS
using JuMP
using JSON
using Pkg

PowerModels.silence()

const CASES = ["case5_risk_sys1", "case5_risk_sys2", "case14_risk",
               "RTS_GMLC_risk"]

function pkg_version(name::AbstractString)
    for (_, info) in Pkg.dependencies()
        info.name == name && return string(info.version)
    end
    return "unknown"
end

statuses(sol, comp, key) = Dict(
    id => get(c, key, nothing) for (id, c) in get(sol, comp, Dict())
)

function solve_case(path::AbstractString, alpha)
    data = PowerModels.parse_file(path)
    if alpha !== nothing
        data["risk_weight"] = alpha
    end
    pd = Dict(id => l["pd"] for (id, l) in data["load"])
    solver = JuMP.optimizer_with_attributes(HiGHS.Optimizer,
                                            "output_flag" => false)
    result = PowerModelsWildfire.run_ops(data, PowerModels.DCPPowerModel,
                                         solver)
    sol = result["solution"]
    served = Dict(id => get(l, "status", 0.0)
                  for (id, l) in get(sol, "load", Dict()))
    PowerModels.update_data!(data, sol)
    return Dict(
        "risk_weight" => get(data, "risk_weight", 0.5),
        "termination_status" => string(result["termination_status"]),
        "objective" => result["objective"],
        "total_risk" => PowerModelsWildfire.calc_total_risk(data),
        "calc_load" => PowerModelsWildfire.calc_load(data),
        "served_mw" => sum(served[id] * pd[id] for id in keys(served);
                           init = 0.0) * data["baseMVA"],
        "load_status" => served,
        "branch_status" => statuses(sol, "branch", "br_status"),
        "gen_status" => statuses(sol, "gen", "gen_status"),
        "bus_status" => statuses(sol, "bus", "status"),
    )
end

function main(args)
    length(args) >= 2 || error("usage: psps_ops_golden.jl <networks dir> " *
                               "<out.json> [alpha ...]")
    dir, out = args[1], args[2]
    alphas = length(args) > 2 ? parse.(Float64, args[3:end]) : [nothing]
    golden = Dict(
        "source" => "PowerModelsWildfire.jl run_ops, DCPPowerModel, HiGHS",
        "versions" => Dict(n => pkg_version(n) for n in
                           ("PowerModelsWildfire", "PowerModels",
                            "PowerModelsRestoration", "HiGHS", "JuMP")),
        "cases" => Dict(),
    )
    for name in CASES
        runs = Dict()
        for a in alphas
            key = a === nothing ? "default" : string(a)
            runs[key] = solve_case(joinpath(dir, name * ".m"), a)
            println(name, " ", key, ": risk ", runs[key]["total_risk"],
                    " calc_load ", runs[key]["calc_load"])
        end
        golden["cases"][name] = runs
    end
    mkpath(dirname(abspath(out)))
    open(out, "w") do io
        JSON.print(io, golden, 1)
    end
    println("wrote ", out)
end

main(ARGS)
