# Introduction and installation

gtopt is a C++ library and solver for generation and transmission
expansion planning (GTEP).  It builds a sparse linear or mixed-integer
program of a multi-stage, multi-scenario power system (network,
generation, storage, hydro cascades, gas and LNG, reserves, emissions)
and solves it with a monolithic solve, SDDP or a cascade of SDDP levels,
through LP solver plugins loaded at run time.  A family of Python tools
converts cases from other planning tools, runs gtopt and checks its
results.

This manual describes release 1.3.0.  It is assembled from the guides in
the repository's `docs/` directory, which remain the reference: each
section of the manual names the guide it comes from in its title, and
the same text is readable on GitHub.  The chapter starts with an overview
and the changes in 1.3.0, then covers the installation of the solver and
of the Python tools.
