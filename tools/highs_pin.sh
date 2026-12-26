# shellcheck shell=bash disable=SC2034  # read by the scripts that source it
# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#
# The HiGHS gtopt ships and tests: ONE place for the pin.
#
# Every release binary, installer and CI job builds the gtopt HiGHS fork
# gtopt-community/HiGHS-dse (MIT, like upstream ERGO-Code/HiGHS): upstream
# HiGHS 1.16.1 plus DSE weight carry-over, the MIP user interrupt
# forwarded to the inner LP solves and the adaptive HiPO engine; built with HiPO
# (-DHIPO=ON -DBUILD_OPENBLAS=ON).  The tag is pinned to its commit: a
# moved tag fails the build.
#
# Plain KEY=VALUE lines only (no quotes, no expansion): sourced by
# tools/build_highs_hipo.sh, tools/build_sealed_deps.sh and
# .github/actions/install-highs, parsed by tools/generate_sbom.py.
# install.sh runs before any checkout (curl | bash), so it carries a copy;
# tools/test_highs_pin.py fails when the copy differs from this file.
#
# Bumping: change the four HIGHS_FORK_* lines, the copy in install.sh,
# the fork table of tools/build_highs_hipo.sh, and re-check the goldens.
# An OpenBLAS bump: the three HIGHS_OPENBLAS_* lines and their copy in
# install.sh.

# HiGHS release the fork is based on (its HConfig.h reports this version;
# = GTOPT_HIGHS_PIN_VERSION in cmake_local/FindHiGHS.cmake).
HIGHS_PIN_VERSION=1.16.1

# The fork gtopt ships.
HIGHS_FORK=dse.9
HIGHS_FORK_TAG=gtopt-1.16.1-dse.9
HIGHS_FORK_COMMIT=524937470e126d407b8931796990d31327837864
HIGHS_FORK_URL=https://github.com/gtopt-community/HiGHS-dse.git

# Build-recipe revision of the pinned fork: the default prefix is
# ~/opt/highs-<pin>-<fork>-<recipe> and every HiGHS CI cache key names
# it.  Bump it when the recipe changes what the prefix holds, so no host
# or cache keeps reusing an old layout (b2: OpenBLAS linked privately
# into libhighs_extras.so, no shared libopenblas.so.0, #1162).  install.sh
# needs no copy: it rebuilds in its own prefix when the layout is old
# (highs_openblas_private).
HIGHS_RECIPE=b2

# OpenBLAS that HiPO links into libhighs_extras.so (shipped in every
# release).  HiGHS's cmake/FindHipoDeps.cmake fetches tag v0.3.30 by
# FetchContent without checking what the tag points at; every build that
# ships it clones the tag itself, refuses another commit and hands the
# checkout to HiGHS as FETCHCONTENT_SOURCE_DIR_OPENBLAS.
HIGHS_OPENBLAS_TAG=v0.3.30
HIGHS_OPENBLAS_COMMIT=993fad6aebbce34a97d3f8c34d6d79d35b64cc48
HIGHS_OPENBLAS_URL=https://github.com/OpenMathLib/OpenBLAS.git

# Upstream origin of the fork (opt-in builds: build_highs_hipo.sh without
# --fork, setup_sandbox.sh --highs-upstream).  Never shipped.
HIGHS_UPSTREAM_TAG=v1.16.1
HIGHS_UPSTREAM_COMMIT=ae2dc9ee986af5687dc9c0bf2759f3d5e8b558da
HIGHS_UPSTREAM_URL=https://github.com/ERGO-Code/HiGHS.git
