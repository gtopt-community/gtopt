#[=======================================================================[.rst:
InstallRpath
------------

Configure ``INSTALL_RPATH`` for a target so that non-system shared libraries
it links against (directly or transitively) can be found at runtime after
``cmake --install``.

Usage::

  include(InstallRpath)
  configure_install_rpath(<target> [<lib_target> ...])
  gtopt_install_with_rpath(<target> <destination>)

``<target>``
  The executable (or MODULE / shared-library plugin) target whose
  ``INSTALL_RPATH`` / ``BUILD_RPATH`` will be set.

``<lib_target>``
  One or more library targets whose link libraries are inspected to
  discover non-system shared-library directories.  If omitted, the link
  libraries of ``<target>`` itself are used.

The function walks the TRANSITIVE link graph of each *lib_target* (falling
back to *target* itself), breadth first: ``LINK_LIBRARIES`` and
``INTERFACE_LINK_LIBRARIES`` of STATIC / OBJECT / INTERFACE targets
(``$<LINK_ONLY:...>`` entries included), and the usage requirements of
IMPORTED shared libraries (Parquet -> Arrow).  It resolves imported-target
locations and plain library paths, and splits system from non-system
directories.  For a plugin (any non-executable target) the targets of
``GTOPT_INSTALL_RPATH_HOST_TARGETS`` (gtopt, gtopt_core) are not walked:
the gtopt executable that dlopens the plugin has already loaded their
libraries.

Search paths (never an empty entry, which ld.so treats as the current
working directory):

``$ORIGIN`` below is ``@loader_path`` on macOS (Mach-O ``LC_RPATH``),
from ``gtopt_rpath_layout()`` in ``LinkerPlatform.cmake``.

* executable (``<prefix>/bin``): ``$ORIGIN``, ``$ORIGIN/../lib``, then the
  absolute non-system library directories;
* plugin (``<prefix>/lib/gtopt/plugins``): ``$ORIGIN``, then the absolute
  directories of the libraries it links (the solver library: non-system
  ones, then system ones such as ``/usr/lib/x86_64-linux-gnu`` for an apt
  libhighs), then ``$ORIGIN/../..`` (= ``<prefix>/lib``) last.  A plugin
  must load the solver library it was linked against: with
  ``<prefix>/lib`` first, a stray older ``libhighs.so.1`` left in
  ``~/.local/lib`` was loaded instead of the HiGHS the plugin was built
  with.  ``$ORIGIN`` stays first, so a bundle that ships
  the solver library next to the plugin still uses its own.

The executable deliberately has no ``$ORIGIN/../..`` entry: for
``~/.local/bin/gtopt`` it would make ``$HOME`` a library search directory.

``gtopt_install_with_rpath()`` installs the target with ``install(PROGRAMS)``
and sets the install ``RUNPATH`` with ``file(RPATH_SET)``.  It replaces
``install(TARGETS)`` because CMake's install-time RPATH rewrite pads the
build-tree RPATH with a trailing ``:`` (an empty entry, i.e. the current
directory) for every installable target.  The build-tree ``BUILD_RPATH`` is
therefore kept at least as long as the install value.

#]=======================================================================]

include_guard(GLOBAL)
include("${CMAKE_CURRENT_LIST_DIR}/LinkerPlatform.cmake")

# Library targets a plugin's host executable already provides (see
# configure_install_rpath): not walked for plugins / shared libraries.
set(GTOPT_INSTALL_RPATH_HOST_TARGETS gtopt gtopt::gtopt gtopt_core
    gtopt::gtopt_core
    CACHE INTERNAL "targets whose libraries gtopt provides to its plugins")

# Helper: try to resolve the library path for an imported target.
# Checks IMPORTED_LOCATION, then every IMPORTED_LOCATION_<CONFIG>, and
# finally falls back to the generic LOCATION property.
function(_resolve_imported_location _target _out_var)
  set(_loc "")

  # 1. IMPORTED_LOCATION (generic)
  get_target_property(_loc ${_target} IMPORTED_LOCATION)

  # 2. IMPORTED_LOCATION_<CONFIG> for each known configuration
  if(NOT _loc)
    get_target_property(_configs ${_target} IMPORTED_CONFIGURATIONS)
    if(_configs)
      foreach(_cfg ${_configs})
        string(TOUPPER "${_cfg}" _uc)
        get_target_property(_loc ${_target} IMPORTED_LOCATION_${_uc})
        if(_loc)
          break()
        endif()
      endforeach()
    endif()
  endif()

  # 3. LOCATION fallback — only for IMPORTED targets.  Reading the LOCATION
  #    property on a target built in THIS project (e.g. a from-source shared
  #    spdlog) is disallowed (CMP0026) and aborts configure.  Such targets land
  #    in the build / install tree that CMake's own (build-time) rpath already
  #    covers, and a plugin dlopen'd into the standalone resolves their symbols
  #    from the instance the standalone already loaded — so resolving them here
  #    is both unnecessary and an error.  Leave _loc empty for them.
  if(NOT _loc)
    get_target_property(_imported ${_target} IMPORTED)
    if(_imported)
      get_property(_loc TARGET ${_target} PROPERTY LOCATION)
    endif()
  endif()

  set(${_out_var} "${_loc}" PARENT_SCOPE)
endfunction()

# Strip the link-only / build-interface generator expressions CMake puts
# in link-library lists: a PRIVATE dependency of a STATIC library is
# recorded in its INTERFACE_LINK_LIBRARIES as ``$<LINK_ONLY:dep>``.  Any
# other generator expression (config conditions, INSTALL_INTERFACE) yields
# an empty value: it cannot be evaluated at configure time.
function(_install_rpath_unwrap _item _out_var)
  set(_v "${_item}")
  while(_v MATCHES "^\\$<(LINK_ONLY|BUILD_INTERFACE|BUILD_LOCAL_INTERFACE|TARGET_NAME_IF_EXISTS):(.*)>$")
    set(_v "${CMAKE_MATCH_2}")
  endwhile()
  if(_v MATCHES "\\$<")
    set(_v "")
  endif()
  set(${_out_var} "${_v}" PARENT_SCOPE)
endfunction()

# Libraries a target links: its own LINK_LIBRARIES (a target built here;
# for a STATIC library also its private dependencies, which the final link
# pulls in) and its INTERFACE_LINK_LIBRARIES (usage requirements, the only
# list of an IMPORTED or INTERFACE target).
function(_install_rpath_links_of _t _out_var)
  set(_links "")
  get_target_property(_imported ${_t} IMPORTED)
  get_target_property(_type ${_t} TYPE)
  if(NOT _imported AND NOT _type STREQUAL "INTERFACE_LIBRARY")
    get_target_property(_l ${_t} LINK_LIBRARIES)
    if(_l)
      list(APPEND _links ${_l})
    endif()
  endif()
  get_target_property(_il ${_t} INTERFACE_LINK_LIBRARIES)
  if(_il)
    list(APPEND _links ${_il})
  endif()
  set(${_out_var} "${_links}" PARENT_SCOPE)
endfunction()

function(configure_install_rpath _target)
  set(_system_lib_dirs "^(/usr/lib|/usr/lib64|/lib|/lib64|/usr/lib/x86_64-linux-gnu|/usr/lib/aarch64-linux-gnu|/usr/lib/arm-linux-gnueabihf|/usr/lib/powerpc64le-linux-gnu|/usr/lib/s390x-linux-gnu)$")
  set(_install_rpaths "")
  # System directories of linked shared libraries: only used for plugins
  # (searched before <prefix>/lib, see the module documentation).
  set(_system_rpaths "")

  get_target_property(_target_type ${_target} TYPE)

  # Determine which targets to inspect for link libraries
  set(_lib_targets ${ARGN})
  if(NOT _lib_targets)
    set(_lib_targets ${_target})
  endif()

  # Targets whose libraries the host executable provides to a plugin: a
  # plugin is dlopen'd into gtopt, which has already loaded Arrow, Parquet,
  # libsodium, ...  Walking them would put e.g. a non-system Arrow
  # directory (~/.local/lib) into every plugin RUNPATH ahead of the system
  # solver directories, the stray-library hazard.
  set(_host_targets "")
  if(NOT _target_type STREQUAL "EXECUTABLE")
    set(_host_targets ${GTOPT_INSTALL_RPATH_HOST_TARGETS})
  endif()

  # Breadth-first walk of the TRANSITIVE link graph (direct libraries
  # first, so the plugin order is kept: the solver
  # library a plugin links comes before anything deeper).  Every STATIC,
  # OBJECT and INTERFACE target is followed, and so is every IMPORTED
  # shared library's INTERFACE_LINK_LIBRARIES (Parquet -> Arrow).  Before,
  # only the direct LINK_LIBRARIES and one INTERFACE level were read: when
  # Arrow moved behind the static gtopt_core (gtopt -> gtopt_core ->
  # Arrow::arrow_shared), a non-system Arrow directory silently fell out
  # of the installed gtopt RUNPATH ("libparquet.so.2600: cannot open
  # shared object file").
  set(_queue "")
  set(_visited "")
  foreach(_lib_target ${_lib_targets})
    if(TARGET ${_lib_target} AND NOT _lib_target IN_LIST _visited)
      list(APPEND _visited ${_lib_target})
      list(APPEND _queue ${_lib_target})
    endif()
  endforeach()

  while(_queue)
    list(POP_FRONT _queue _t)
    _install_rpath_links_of(${_t} _links)
    foreach(_raw IN LISTS _links)
      _install_rpath_unwrap("${_raw}" _item)
      if(NOT _item)
        continue()
      endif()
      if(TARGET ${_item})
        get_target_property(_aliased ${_item} ALIASED_TARGET)
        if(_aliased)
          set(_item ${_aliased})
        endif()
        if(_item IN_LIST _visited OR _item IN_LIST _host_targets)
          continue()
        endif()
        list(APPEND _visited ${_item})
        get_target_property(_type ${_item} TYPE)
        if(_type MATCHES "SHARED_LIBRARY|UNKNOWN_LIBRARY|MODULE_LIBRARY")
          _resolve_imported_location(${_item} _loc)
          if(_loc AND EXISTS "${_loc}")
            get_filename_component(_dir "${_loc}" DIRECTORY)
            if(NOT _dir MATCHES "${_system_lib_dirs}")
              list(APPEND _install_rpaths "${_dir}")
            else()
              list(APPEND _system_rpaths "${_dir}")
            endif()
          endif()
          # An IMPORTED shared library's own usage requirements (Parquet
          # needs Arrow); a shared library built here carries its own
          # RUNPATH, so its private dependencies are not ours.
          get_target_property(_imp ${_item} IMPORTED)
          if(_imp)
            list(APPEND _queue ${_item})
          endif()
        elseif(_type MATCHES "STATIC_LIBRARY|OBJECT_LIBRARY|INTERFACE_LIBRARY")
          list(APPEND _queue ${_item})
        endif()
      elseif(EXISTS "${_item}" AND NOT IS_DIRECTORY "${_item}")
        # Plain library path (e.g. /opt/coinor/lib/libOsiClp.so, or the
        # paths inside a pkg_check_modules(... IMPORTED_TARGET) target such
        # as PkgConfig::IPOPT / PkgConfig::HIGHS).
        get_filename_component(_dir "${_item}" DIRECTORY)
        if(NOT _dir MATCHES "${_system_lib_dirs}")
          list(APPEND _install_rpaths "${_dir}")
        else()
          list(APPEND _system_rpaths "${_dir}")
        endif()
      endif()
    endforeach()
  endwhile()

  # Filter empty entries and duplicates.
  list(FILTER _install_rpaths EXCLUDE REGEX "^$")
  list(REMOVE_DUPLICATES _install_rpaths)
  list(FILTER _system_rpaths EXCLUDE REGEX "^$")
  list(REMOVE_DUPLICATES _system_rpaths)

  set(_type ${_target_type})

  # Install value: build-tree directories (e.g. a from-source spdlog) are
  # meaningless after install and are dropped.
  set(_absolute_install "")
  foreach(_dir IN LISTS _install_rpaths)
    cmake_path(IS_PREFIX CMAKE_BINARY_DIR "${_dir}" NORMALIZE _in_build)
    if(NOT _in_build)
      list(APPEND _absolute_install "${_dir}")
    endif()
  endforeach()
  # Layout-relative entries: `$ORIGIN` (sibling libraries, e.g. the CI
  # artifact that ships libspdlog / libhighs next to the binary and plugins)
  # plus the path from the install location to <prefix>/lib, where the
  # shared libspdlog.so.1.17 is installed.
  # (<prefix>/lib/gtopt/plugins: the linked solver library directories
  # before <prefix>/lib, so a stray same-soname library there is never
  # loaded instead.)  `$ORIGIN` on ELF, `@loader_path` on
  # Mach-O (LinkerPlatform.cmake).
  gtopt_rpath_layout(_install_value "${_type}" "${_absolute_install}"
                     "${_system_rpaths}")
  gtopt_rpath_origin(_origin)

  # Build-tree value: `$ORIGIN` plus absolute directories only, padded with
  # build-tree directories so file(RPATH_SET) at install time always fits.
  set(_build_value "${_origin}" "${CMAKE_BINARY_DIR}/lib" ${_install_rpaths})
  list(JOIN _install_value ":" _install_str)
  list(JOIN _build_value ":" _build_str)
  string(LENGTH "${_install_str}" _install_len)
  string(LENGTH "${_build_str}" _build_len)
  set(_pad 0)
  # (Mach-O: each LC_RPATH is its own load command, nothing to pad.)
  while(NOT APPLE AND _build_len LESS _install_len)
    math(EXPR _pad "${_pad} + 1")
    list(APPEND _build_value "${CMAKE_BINARY_DIR}/lib/rpath-pad-${_pad}")
    list(JOIN _build_value ":" _build_str)
    string(LENGTH "${_build_str}" _build_len)
  endwhile()

  set_target_properties(${_target} PROPERTIES
    INSTALL_RPATH "${_install_value}"
    BUILD_RPATH "${_build_value}"
  )
endfunction()

# Install <target> into <destination> (relative to CMAKE_INSTALL_PREFIX) and
# set its RUNPATH to the INSTALL_RPATH computed by configure_install_rpath().
# See the module documentation for why install(TARGETS) is not used.
function(gtopt_install_with_rpath _target _destination)
  # A sealed build packages the plugins the build produced, whatever was
  # configured (tools/package_sealed_release.sh): a plugin that was not
  # built is skipped instead of failing the install.
  # GTOPT_INSTALL_BUILT_PLUGINS_ONLY does the same for the release
  # tarball (.github/workflows/release.yml: only the HiGHS plugin is built).
  set(_optional "")
  if((GTOPT_SEALED OR GTOPT_INSTALL_BUILT_PLUGINS_ONLY)
     AND _destination STREQUAL "lib/gtopt/plugins")
    set(_optional OPTIONAL)
  endif()
  # Mach-O: file(RPATH_SET) edits ELF / XCOFF only.  install(TARGETS)
  # rewrites LC_RPATH with install_name_tool, and the empty-entry padding
  # problem below is ELF-only (one load command per Mach-O rpath).
  if(APPLE)
    install(TARGETS ${_target}
            RUNTIME DESTINATION "${_destination}" ${_optional}
            LIBRARY DESTINATION "${_destination}" ${_optional})
    return()
  endif()
  install(PROGRAMS "$<TARGET_FILE:${_target}>" DESTINATION "${_destination}"
          ${_optional})

  get_target_property(_rpath ${_target} INSTALL_RPATH)
  if(NOT _rpath)
    return()
  endif()
  list(JOIN _rpath ":" _rpath_str)
  string(REPLACE "$" "\\$" _rpath_esc "${_rpath_str}")
  set(_file "\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/${_destination}/$<TARGET_FILE_NAME:${_target}>")
  install(CODE "if(EXISTS \"${_file}\")
    file(RPATH_SET FILE \"${_file}\" NEW_RPATH \"${_rpath_esc}\")
  endif()")
  if(CMAKE_STRIP)
    install(CODE "
      if(CMAKE_INSTALL_DO_STRIP AND EXISTS \"${_file}\")
        execute_process(COMMAND \"${CMAKE_STRIP}\" \"${_file}\")
      endif()")
  endif()
endfunction()
