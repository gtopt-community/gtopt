#[=======================================================================[.rst:
MacLibcxx
---------

macOS with a non-Apple LLVM clang (Homebrew ``llvm``): build and link
against the libc++ that ships with that compiler, not the system one.

The headers of a Homebrew LLVM carry Apple's availability markup: a
library feature the *system* ``/usr/lib/libc++.1.dylib`` of the
deployment target lacks is marked unavailable.  Floating-point
``std::from_chars`` (LLVM 20) is "introduced in macOS 26.0", so on
macOS 15 every ``from_chars(..., double&)`` call fails to compile.  The
compiler's own ``<prefix>/lib/c++/libc++.dylib`` has those symbols, so:

* ``-D_LIBCPP_DISABLE_AVAILABILITY`` (the libc++ switch that drops the
  markup);
* ``-L<prefix>/lib/c++`` (and ``<prefix>/lib/unwind`` + ``-lunwind`` when
  present, as Homebrew's ``llvm`` caveats ask) and an ``LC_RPATH`` to
  that directory, so the binaries load the same libc++ they were
  compiled against.

Only when ``APPLE``, the compiler id is ``Clang`` (Apple clang and its
system libc++ are left alone) and ``<prefix>/lib/c++/libc++.dylib``
exists.  ``GTOPT_MACOS_COMPILER_LIBCXX`` (default ``ON``) turns it off.
Included by ``all/`` (global scope) and by the library project; the
include guard makes the second include a no-op.

#]=======================================================================]

include_guard(GLOBAL)

if(NOT APPLE OR NOT CMAKE_CXX_COMPILER_ID STREQUAL "Clang")
  return()
endif()

option(GTOPT_MACOS_COMPILER_LIBCXX
       "macOS + LLVM clang: link the compiler's own libc++ (not the system one)"
       ON)
if(NOT GTOPT_MACOS_COMPILER_LIBCXX)
  return()
endif()

file(REAL_PATH "${CMAKE_CXX_COMPILER}" _gtopt_cxx_real)
get_filename_component(_gtopt_llvm_prefix "${_gtopt_cxx_real}" DIRECTORY)
get_filename_component(_gtopt_llvm_prefix "${_gtopt_llvm_prefix}" DIRECTORY)
set(_gtopt_libcxx_dir "${_gtopt_llvm_prefix}/lib/c++")
if(NOT EXISTS "${_gtopt_libcxx_dir}/libc++.dylib")
  message(STATUS "macOS libc++: ${_gtopt_libcxx_dir}/libc++.dylib not found, "
                 "using the system libc++")
  return()
endif()

add_compile_definitions(_LIBCPP_DISABLE_AVAILABILITY)
add_link_options("-L${_gtopt_libcxx_dir}" "-Wl,-rpath,${_gtopt_libcxx_dir}")
set(_gtopt_unwind_dir "${_gtopt_llvm_prefix}/lib/unwind")
if(EXISTS "${_gtopt_unwind_dir}/libunwind.dylib")
  add_link_options("-L${_gtopt_unwind_dir}" "-lunwind")
endif()
message(STATUS "macOS libc++: the compiler's own (${_gtopt_libcxx_dir})")

unset(_gtopt_cxx_real)
unset(_gtopt_llvm_prefix)
unset(_gtopt_libcxx_dir)
unset(_gtopt_unwind_dir)
