# libdispatch (swift-corelibs-libdispatch) with libobjc2's blocks runtime.
#
# Upstream builds its own BlocksRuntime, which would give a program two blocks
# runtimes next to libobjc2's.  As in tools-windows-msvc (MIT), a copy of the
# sources is patched to use an existing one when BlocksRuntime_INCLUDE_DIR and
# BlocksRuntime_LIBRARIES are given (its FindBlocksRuntime.cmake), plus the
# two Windows fixes from there.  The copy is built after libobjc with
# upstream's CMake build (ExternalProject) into a staging prefix in the build
# tree; this file installs it into the sysroot:
#   include/<triple>/dispatch, include/<triple>/os   headers (also private
#       ones, which gnustep-base uses; GSConfig.h includes them)
#   SHARED  libdispatch.so / dispatch.dll and its import library dispatch.lib
#   STATIC  libdispatch.a / libdispatch.lib (MSVC, next to the import library)
include(ExternalProject)

set(GNUSTEP_LIBDISPATCH_SOURCE_DIR "" CACHE PATH "swift-corelibs-libdispatch source tree")
set(GSD "${GNUSTEP_LIBDISPATCH_SOURCE_DIR}")
if(NOT EXISTS "${GSD}/dispatch/dispatch.h")
  message(FATAL_ERROR "libdispatch sources not found in '${GSD}'")
endif()
if(MINGW OR (WIN32 AND GS_ARCH_X86))
  message(FATAL_ERROR "libdispatch: no MinGW or 32-bit Windows support upstream.")
endif()

# --- Patched copy ---------------------------------------------------------------
set(GSD_SRC "${CMAKE_CURRENT_BINARY_DIR}/libdispatch-src")
set(_patched CMakeLists.txt src/CMakeLists.txt os/generic_win_base.h
  src/event/event_windows.c)
# The patched files are written separately, so they keep their time stamps.
string(REGEX REPLACE "([][+.*()^$?|\\])" "\\\\\\1" _esc "${GSD}")
string(REPLACE "." "\\." _p "${_patched}")
string(REPLACE ";" "|" _p "${_p}")
file(COPY "${GSD}/" DESTINATION "${GSD_SRC}" PATTERN ".git" EXCLUDE
  REGEX "^${_esc}/(${_p})$" EXCLUDE)

# gsd_patch(<file> <from> <to> [<from> <to>...]): exact replacements, each
# of which must match.
function(gsd_patch file)
  file(READ "${GSD}/${file}" text)
  set(args ${ARGN})
  while(args)
    list(POP_FRONT args from to)
    string(FIND "${text}" "${from}" at)
    if(at EQUAL -1)
      message(FATAL_ERROR "libdispatch: '${from}' not found in ${file}")
    endif()
    string(REPLACE "${from}" "${to}" text "${text}")
  endwhile()
  gs_write_if_changed("${GSD_SRC}/${file}" "${text}")
endfunction()

# tools-windows-msvc patches/libdispatch-own-blocksruntime.patch
gsd_patch(CMakeLists.txt
  "if(NOT APPLE)\n  add_subdirectory(src/BlocksRuntime)"
  "find_package(BlocksRuntime QUIET)\nif(NOT APPLE AND NOT BlocksRuntime_FOUND)\n  add_subdirectory(src/BlocksRuntime)")
if(WIN32)
  # patches/libdispatch-fix-redefinitions.patch: MAX and MIN may already be
  # defined, and pthread_attr_t must not clash with a pthreads header.
  gsd_patch(os/generic_win_base.h
    "#define MAX(a,b) (((a)>(b))?(a):(b))"
    "#ifndef MAX\n#define MAX(a,b) (((a)>(b))?(a):(b))\n#endif"
    "#define MIN(a,b) (((a)<(b))?(a):(b))"
    "#ifndef MIN\n#define MIN(a,b) (((a)<(b))?(a):(b))\n#endif"
    "typedef void pthread_attr_t;"
    "typedef struct pthread_attr_t_ * pthread_attr_t;")
  # patches/libdispatch-fix-socket-closed.patch: a socket closed before its
  # source is cancelled is not an error.
  gsd_patch(src/event/event_windows.c
    "\t\tif (iResult != 0) {\n\t\t\tDISPATCH_INTERNAL_CRASH(WSAGetLastError(), \"WSAEventSelect\");"
    "\t\tif (iResult != 0 && WSAGetLastError() != WSAENOTSOCK) {\n\t\t\tDISPATCH_INTERNAL_CRASH(WSAGetLastError(), \"WSAEventSelect\");")
  # The Windows SDK names its import libraries in lower case (advapi32.lib);
  # the mixed-case names only work on a case-insensitive file system, not
  # when cross building.
  gsd_patch(src/CMakeLists.txt
    "    AdvAPI32\n    ShLwApi\n    WS2_32\n    WinMM\n"
    "    advapi32\n    shlwapi\n    ws2_32\n    winmm\n")
else()
  gsd_patch(src/CMakeLists.txt)
  gsd_patch(os/generic_win_base.h)
  gsd_patch(src/event/event_windows.c)
endif()

# --- Build ----------------------------------------------------------------------
set(GSD_PREFIX "${CMAKE_CURRENT_BINARY_DIR}/libdispatch-prefix")
set(_shared ON)
if(GNUSTEP_LINKAGE STREQUAL "STATIC")
  set(_shared OFF)
endif()
if(WIN32)
  if(_shared)
    set(GSD_LIB "${GSD_PREFIX}/lib/dispatch.lib")
    set(GSD_DLL "${GSD_PREFIX}/bin/dispatch.dll")
  else()
    set(GSD_LIB "${GSD_PREFIX}/lib/dispatch.lib")
  endif()
elseif(_shared)
  set(GSD_LIB "${GSD_PREFIX}/lib/libdispatch.so")
else()
  set(GSD_LIB "${GSD_PREFIX}/lib/libdispatch.a")
endif()

set(_cflags "")
if(WIN32 AND NOT _shared)
  # The static libobjc: no dllimport for the blocks runtime.
  set(_cflags "-DOBJC_STATIC -static-libclosure")
endif()
foreach(m IN LISTS CMAKE_C_FLAGS)
  string(APPEND _cflags " ${m}")
endforeach()
# Upstream builds with -Werror except for MSVC targets, and queue.c sets
# _dispatch_program_is_probably_callback_driven without reading it, which
# this toolchain's clang reports as -Wunused-but-set-global (clang 20 has no
# such warning).  -Wno-error=... survives the later -Werror; it is
# added only where the compiler knows the warning, as older clangs would warn
# about an unknown option, which -Werror makes an error.
include(CheckCCompilerFlag)
check_c_compiler_flag(-Wunused-but-set-global GSD_HAVE_UNUSED_BUT_SET_GLOBAL)
if(GSD_HAVE_UNUSED_BUT_SET_GLOBAL)
  string(APPEND _cflags " -Wno-error=unused-but-set-global")
endif()
ExternalProject_Add(gs-libdispatch
  SOURCE_DIR "${GSD_SRC}"
  BINARY_DIR "${CMAKE_CURRENT_BINARY_DIR}/libdispatch-build"
  INSTALL_DIR "${GSD_PREFIX}"
  CMAKE_GENERATOR "${CMAKE_GENERATOR}"
  CMAKE_ARGS
    "-DCMAKE_MAKE_PROGRAM=${CMAKE_MAKE_PROGRAM}"
    "-DCMAKE_TOOLCHAIN_FILE=${CMAKE_TOOLCHAIN_FILE}"
    "-DCMAKE_BUILD_TYPE=${CMAKE_BUILD_TYPE}"
    "-DCMAKE_INSTALL_PREFIX=<INSTALL_DIR>"
    -DCMAKE_INSTALL_LIBDIR=lib
    -DCMAKE_POLICY_DEFAULT_CMP0091=NEW
    "-DCMAKE_MSVC_RUNTIME_LIBRARY=${CMAKE_MSVC_RUNTIME_LIBRARY}"
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON
    "-DCMAKE_C_FLAGS=${_cflags}"
    "-DCMAKE_CXX_FLAGS=${_cflags}"
    -DBUILD_SHARED_LIBS=${_shared}
    -DBUILD_TESTING=OFF
    -DENABLE_SWIFT=OFF
    -DINSTALL_PRIVATE_HEADERS=ON
    "-DBlocksRuntime_INCLUDE_DIR=${OBJC2_INCLUDE_DIR}"
    "-DBlocksRuntime_LIBRARIES=$<TARGET_LINKER_FILE:objc>"
  BUILD_BYPRODUCTS "${GSD_LIB}"
  DEPENDS objc
  USES_TERMINAL_BUILD ON)

add_library(gs::dispatch UNKNOWN IMPORTED GLOBAL)
set_target_properties(gs::dispatch PROPERTIES IMPORTED_LOCATION "${GSD_LIB}")
if(WIN32)
  # Upstream's list, plus ole32 (CoInitializeEx in queue.c), which the DLL
  # gets from CMake's default Windows libraries.
  set(_dsys advapi32 shlwapi ws2_32 winmm synchronization ole32)
else()
  set(_dsys rt Threads::Threads)
endif()
if(NOT _shared)
  set_property(TARGET gs::dispatch PROPERTY INTERFACE_LINK_LIBRARIES ${_dsys})
  set_property(TARGET gs::dispatch PROPERTY INTERFACE_COMPILE_DEFINITIONS dispatch_STATIC)
endif()
add_dependencies(gs::dispatch gs-libdispatch)
set(GS_DEP_NAME_gs::dispatch dispatch)

# The headers as installed, for configure checks before the build (copied
# from the sources; the private ones go into dispatch/ as upstream installs
# them).
set(GSD_INC "${CMAKE_CURRENT_BINARY_DIR}/libdispatch-include")
file(GLOB _h "${GSD}/dispatch/*.h" "${GSD}/private/*.h")
file(COPY ${_h} DESTINATION "${GSD_INC}/dispatch")
file(GLOB _h "${GSD_SRC}/os/generic_*.h" "${GSD}/os/object.h")
file(COPY ${_h} DESTINATION "${GSD_INC}/os")
set_property(TARGET gs::dispatch PROPERTY INTERFACE_INCLUDE_DIRECTORIES "${GSD_INC}")

# --- Install ----------------------------------------------------------------------
install(DIRECTORY "${GSD_PREFIX}/include/dispatch" "${GSD_PREFIX}/include/os"
  DESTINATION "${GS_ARCH_INCDIR}")
if(_shared)
  if(WIN32)
    install(FILES "${GSD_DLL}" DESTINATION "${GS_BINDIR}")
    install(FILES "${GSD_LIB}" DESTINATION "${GS_LIBDIR}")
  else()
    install(FILES "${GSD_LIB}" DESTINATION "${GS_LIBDIR}")
  endif()
elseif(GS_MSVC)
  install(FILES "${GSD_LIB}" DESTINATION "${GS_LIBDIR}" RENAME libdispatch.lib)
else()
  install(FILES "${GSD_LIB}" DESTINATION "${GS_LIBDIR}")
endif()
if(GNUSTEP_INSTALL_HEADERS)
  install(FILES "${GSD}/LICENSE" DESTINATION share/GNUstep/licenses/libdispatch)
endif()
