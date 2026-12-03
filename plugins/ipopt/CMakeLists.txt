#[=======================================================================[.rst:
gtopt_nlp_ipopt
---------------

MODULE library implementing the NlpBackend interface (nlp_backend.hpp)
with Ipopt (EPL-2.0, https://github.com/coin-or/Ipopt).  Ipopt is linked
dynamically and ONLY into this plugin: the gtopt core never links it.

#]=======================================================================]

include(GtoptPlugin)

gtopt_add_solver_plugin(
  NAME       gtopt_nlp_ipopt
  SOURCES    ipopt_nlp_plugin.cpp
  INCLUDES   "${IPOPT_INCLUDE_DIRS}"
  LIBRARIES  ${IPOPT_LINK_LIBRARIES}
)

# A source-built Ipopt keeps its third-party libraries (libspral,
# libcoinmumps -> libcoinmetis) next to libipopt without RUNPATHs of
# their own.  DT_RUNPATH applies only to the plugin's direct NEEDED
# entries, so those transitive loads fail ("libcoinmetis.so.2: cannot
# open shared object file"); a DT_RPATH is also searched for the
# dependencies of dependencies.
if(CMAKE_SYSTEM_NAME STREQUAL "Linux")
  target_link_options(gtopt_nlp_ipopt PRIVATE "LINKER:--disable-new-dtags")
endif()
