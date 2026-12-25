#[=======================================================================[.rst:
gtopt_solver_mindopt
--------------------

MODULE library implementing the SolverBackend interface via the MindOpt
C API (``libmindopt``).  Uses the MindOpt C API directly for full access
to MindOpt LP/MIP features.

#]=======================================================================]

include(GtoptPlugin)

# The backend checks $LIBMILP_PATH with the sealed-install / strict-trust
# helpers (#1214 H11), which pull libsodium into this plugin.  The plugin
# RUNPATH skips gtopt's host targets, so name libsodium here: its directory
# then reaches the installed RUNPATH (gtopt.install_runpath checks it).
if(TARGET PkgConfig::SODIUM)
  set(_mindopt_sodium PkgConfig::SODIUM)
else()
  set(_mindopt_sodium ${SODIUM_LIBRARY})
endif()

gtopt_add_solver_plugin(
  NAME       gtopt_solver_mindopt
  SOURCES    mindopt_solver_backend.cpp mindopt_plugin.cpp
  INCLUDES   "${MINDOPT_INCLUDE_DIRS}"
  LIBRARIES  ${MINDOPT_LIBRARIES} ${_mindopt_sodium}
)
