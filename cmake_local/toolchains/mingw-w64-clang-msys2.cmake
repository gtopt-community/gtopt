# SPDX-License-Identifier: AGPL-3.0-or-later OR LicenseRef-gtopt-commercial
#[=======================================================================[.rst:
mingw-w64-clang-msys2
---------------------

Cross-compile gtopt for Windows x64 FROM LINUX: the host's clang/lld in
MinGW mode (``--target=x86_64-w64-mingw32``) against an MSYS2 ``ucrt64``
tree unpacked as the sysroot.  The sysroot supplies everything the
target needs: the mingw-w64 UCRT headers and CRT, winpthreads, the GCC
runtime and libstdc++ (headers, import libraries, DLLs) and the
prebuilt dependencies (Arrow/Parquet, Boost, HiGHS, COIN-OR, zstd, lz4,
snappy, zlib, libsodium, OpenBLAS).  The C++ ABI is the one of the MSYS2
packages (Itanium ABI, libstdc++, SEH), so gtopt links the prebuilt
C++ libraries (Arrow) directly.

Used by ``tools/windows_wine_check.sh`` (see docs/design/windows-port.md,
"Validating under Wine").  Inputs (cache or environment):

``GTOPT_MSYS2_SYSROOT``
  The unpacked ucrt64 tree (the directory with ``include/``, ``lib/``,
  ``bin/``), e.g. ``~/.local/opt/msys2-ucrt64-20261205/ucrt64``.
``GTOPT_MINGW_CLANG_VERSION``
  Suffix of the host LLVM tools (default ``22``: ``clang-22``, ...).

#]=======================================================================]

set(CMAKE_SYSTEM_NAME Windows)
set(CMAKE_SYSTEM_PROCESSOR x86_64)

if(NOT GTOPT_MSYS2_SYSROOT)
  set(GTOPT_MSYS2_SYSROOT "$ENV{GTOPT_MSYS2_SYSROOT}")
endif()
if(NOT GTOPT_MSYS2_SYSROOT OR NOT EXISTS "${GTOPT_MSYS2_SYSROOT}/include")
  message(FATAL_ERROR
    "GTOPT_MSYS2_SYSROOT must name an unpacked MSYS2 ucrt64 tree "
    "(got '${GTOPT_MSYS2_SYSROOT}')")
endif()
if(NOT GTOPT_MINGW_CLANG_VERSION)
  set(GTOPT_MINGW_CLANG_VERSION "$ENV{GTOPT_MINGW_CLANG_VERSION}")
endif()
if(NOT GTOPT_MINGW_CLANG_VERSION)
  set(GTOPT_MINGW_CLANG_VERSION 22)
endif()
set(GTOPT_MSYS2_SYSROOT "${GTOPT_MSYS2_SYSROOT}"
    CACHE PATH "Unpacked MSYS2 ucrt64 tree (sysroot)")
set(GTOPT_MINGW_CLANG_VERSION "${GTOPT_MINGW_CLANG_VERSION}"
    CACHE STRING "Suffix of the host LLVM tools")
# try_compile projects re-read this file: pass the inputs on.
list(APPEND CMAKE_TRY_COMPILE_PLATFORM_VARIABLES
     GTOPT_MSYS2_SYSROOT GTOPT_MINGW_CLANG_VERSION)

set(_gtopt_triple x86_64-w64-mingw32)
set(_v "${GTOPT_MINGW_CLANG_VERSION}")

set(CMAKE_C_COMPILER "clang-${_v}")
set(CMAKE_CXX_COMPILER "clang++-${_v}")
set(CMAKE_C_COMPILER_TARGET ${_gtopt_triple})
set(CMAKE_CXX_COMPILER_TARGET ${_gtopt_triple})
set(CMAKE_RC_COMPILER "llvm-windres-${_v}")
set(CMAKE_RC_FLAGS_INIT "-I${GTOPT_MSYS2_SYSROOT}/include")
set(CMAKE_AR "/usr/bin/llvm-ar-${_v}" CACHE FILEPATH "")
set(CMAKE_RANLIB "/usr/bin/llvm-ranlib-${_v}" CACHE FILEPATH "")
set(CMAKE_DLLTOOL "/usr/bin/llvm-dlltool-${_v}" CACHE FILEPATH "")
set(CMAKE_OBJDUMP "/usr/bin/llvm-objdump-${_v}" CACHE FILEPATH "")
set(CMAKE_SYSROOT "${GTOPT_MSYS2_SYSROOT}")

# MinGW mode of lld; the GCC runtime and libstdc++ of the sysroot.
set(CMAKE_EXE_LINKER_FLAGS_INIT "-fuse-ld=lld")
set(CMAKE_SHARED_LINKER_FLAGS_INIT "-fuse-ld=lld")
set(CMAKE_MODULE_LINKER_FLAGS_INIT "-fuse-ld=lld")
set(CMAKE_CXX_FLAGS_INIT "-stdlib=libstdc++")
# What the MSYS2 g++ driver adds on its own: winpthreads (posix thread
# model: std::thread, call_once, stop_token) and libstdc++exp (std::print).
set(CMAKE_CXX_STANDARD_LIBRARIES "-lstdc++exp -lpthread" CACHE STRING "")
set(CMAKE_C_STANDARD_LIBRARIES "-lpthread" CACHE STRING "")

set(CMAKE_FIND_ROOT_PATH "${GTOPT_MSYS2_SYSROOT}")
set(CMAKE_FIND_ROOT_PATH_MODE_PROGRAM NEVER)
set(CMAKE_FIND_ROOT_PATH_MODE_LIBRARY ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_INCLUDE ONLY)
set(CMAKE_FIND_ROOT_PATH_MODE_PACKAGE ONLY)

# pkg-config: the host binary, the sysroot's .pc files only.  MSYS2's
# .pc files say prefix=/ucrt64, so the pkg-config sysroot is the parent
# of the ucrt64 tree.
get_filename_component(_gtopt_pc_root "${GTOPT_MSYS2_SYSROOT}" DIRECTORY)
set(ENV{PKG_CONFIG_SYSROOT_DIR} "${_gtopt_pc_root}")
set(ENV{PKG_CONFIG_LIBDIR} "${GTOPT_MSYS2_SYSROOT}/lib/pkgconfig")
set(ENV{PKG_CONFIG_PATH} "")

# Runs the test executables discovered at build time under Wine.
if(NOT CMAKE_CROSSCOMPILING_EMULATOR)
  find_program(_gtopt_wine NAMES wine wine64)
  if(_gtopt_wine)
    set(CMAKE_CROSSCOMPILING_EMULATOR "${_gtopt_wine}")
  endif()
endif()
