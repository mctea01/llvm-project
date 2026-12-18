# libobjc2 built from its sources with the options of its own CMakeLists.txt,
# but with robin-map taken from ROBIN_MAP_SOURCE_DIR (no FetchContent), the
# EH trampoline generated without sed, and static and shared libraries with
# different names on MSVC targets (objc.lib import library, libobjc.lib static).
#
# Local change: on Windows the installed objc/objc-visibility.h leaves
# OBJC_PUBLIC empty when OBJC_STATIC is defined.  Upstream always uses
# dllimport for clients, which is wrong for a static runtime.  The static
# library is built with OBJC_STATIC too, so it exports nothing.
# Also <Windows.h> is spelled <windows.h>, and for static MSVC builds
# mutation.m is replaced, see below.
set(OBJC2 ${LIBOBJC2_SOURCE_DIR})
if(NOT EXISTS "${OBJC2}/objc/objc-visibility.h")
  message(FATAL_ERROR "libobjc2 sources not found in ${OBJC2}")
endif()
if(NOT EXISTS "${ROBIN_MAP_SOURCE_DIR}/include/tsl/robin_map.h")
  message(FATAL_ERROR "robin-map sources not found in ${ROBIN_MAP_SOURCE_DIR}")
endif()

# Work on a copy so the patched header is the one every source sees, also
# through #include "objc/..." from the source directory itself.
set(OBJC2_SRC "${CMAKE_CURRENT_BINARY_DIR}/libobjc2-src")
file(COPY "${OBJC2}/" DESTINATION "${OBJC2_SRC}"
  PATTERN ".git" EXCLUDE PATTERN "Test" EXCLUDE)
file(READ "${OBJC2}/objc/objc-visibility.h" _vis)
set(_vis_old "#if defined _WIN32 || defined __CYGWIN__\n#\tifdef __OBJC_RUNTIME_INTERNAL__")
set(_vis_new "#if defined _WIN32 || defined __CYGWIN__\n#\tif defined(OBJC_STATIC)\n#\t\tdefine OBJC_PUBLIC\n#\telif defined(__OBJC_RUNTIME_INTERNAL__)")
string(FIND "${_vis}" "${_vis_old}" _pos)
if(_pos EQUAL -1)
  message(FATAL_ERROR "objc/objc-visibility.h changed upstream; update the OBJC_STATIC patch.")
endif()
string(REPLACE "${_vis_old}" "${_vis_new}" _vis "${_vis}")
file(WRITE "${OBJC2_SRC}/objc/objc-visibility.h" "${_vis}")

# MinGW-w64 headers are lower case (windows.h). Windows file systems do not
# care, but a cross build on a case-sensitive host needs the real name.
file(READ "${OBJC2}/safewindows.h" _sw)
string(REPLACE "#include <Windows.h>" "#include <windows.h>" _sw "${_sw}")
file(WRITE "${OBJC2_SRC}/safewindows.h" "${_sw}")

# objc_enumerationMutation is weak so that gnustep-base can replace it. In a
# static link for MSVC both definitions are COFF weak externals, which
# lld-link and link.exe report as duplicates; there the runtime's default
# becomes an /alternatename fallback instead, as MSVC does for its own
# defaults. /alternatename takes decorated names, so x86 adds the leading
# underscore.
if(GS_MSVC AND GNUSTEP_LINKAGE STREQUAL "STATIC")
  file(WRITE "${OBJC2_SRC}/mutation.m" [=[
#include <stdio.h>
#include <stdlib.h>

void __objc_enumerationMutation_default(void *obj)
{
	fprintf(stderr, "Mutation occurred during enumeration.");
	abort();
}
#if defined(_M_IX86)
#pragma comment(linker, "/alternatename:_objc_enumerationMutation=___objc_enumerationMutation_default")
#else
#pragma comment(linker, "/alternatename:objc_enumerationMutation=__objc_enumerationMutation_default")
#endif
]=])
endif()

set(libobjc_VERSION 4.6)
set(_o ${OBJC2_SRC})
set(objc_ASM_SRCS ${_o}/block_trampolines.S ${_o}/objc_msgSend.S)
set(objc_OBJCXX_SRCS ${_o}/arc.mm)
set(objc_OBJC_SRCS ${_o}/NSBlocks.m ${_o}/associate.m ${_o}/blocks_runtime_np.m
  ${_o}/properties.m ${_o}/blocks_runtime.m)
set(objc_C_SRCS
  alias_table.c block_to_imp.c builtin_classes.c caps.c category_loader.c
  class_table.c dtable.c encoding2.c gc_none.c hooks.c ivar.c loader.c
  mutation.m protocol.c runtime.c sarray2.c sendmsg2.c fast_paths.m)
list(TRANSFORM objc_C_SRCS PREPEND "${_o}/")
set(objc_CXX_SRCS ${_o}/selector_table.cc)
set(objc_HDRS
  Availability.h Object.h Protocol.h capabilities.h developer.h encoding.h
  hooks.h message.h objc-api.h objc-arc.h objc-auto.h objc-class.h
  objc-exception.h objc-runtime.h objc-visibility.h objc.h runtime-deprecated.h
  runtime.h slot.h blocks_private.h blocks_runtime.h)
list(TRANSFORM objc_HDRS PREPEND "${_o}/objc/")

if(WIN32)
  set(OBJC_OLDABI_COMPAT OFF)
else()
  set(OBJC_OLDABI_COMPAT ON)
endif()
if(OBJC_OLDABI_COMPAT)
  list(APPEND objc_C_SRCS ${_o}/legacy.c ${_o}/abi_version.c ${_o}/statics_loader.c)
endif()

if(GS_MSVC)
  list(APPEND objc_CXX_SRCS ${_o}/eh_win32_msvc.cc)
elseif(MINGW)
  list(APPEND objc_CXX_SRCS ${_o}/objcxx_eh.cc ${_o}/objcxx_eh_mingw.cc)
else()
  list(APPEND objc_C_SRCS ${_o}/eh_personality.c)
  list(APPEND objc_CXX_SRCS ${_o}/objcxx_eh.cc)
  # Upstream pipes the compiler output through sed; do the same in CMake.
  set(_tramp "${CMAKE_CURRENT_BINARY_DIR}/eh_trampoline.S")
  set(_tramp_flags)
  if(CMAKE_CXX_COMPILER_TARGET)
    list(APPEND _tramp_flags "${CMAKE_CXX_COMPILE_OPTIONS_TARGET}${CMAKE_CXX_COMPILER_TARGET}")
  endif()
  add_custom_command(OUTPUT "${_tramp}"
    COMMAND ${CMAKE_CXX_COMPILER} ${_tramp_flags} -fPIC -S "${_o}/eh_trampoline.cc"
            -o "${_tramp}.in" -fexceptions -fno-inline
    COMMAND ${CMAKE_COMMAND} -DIN=${_tramp}.in -DOUT=${_tramp}
            -DFROM=__gxx_personality_v0 -DTO=test_eh_personality
            -P "${CMAKE_CURRENT_LIST_DIR}/replace.cmake"
    MAIN_DEPENDENCY "${_o}/eh_trampoline.cc"
    VERBATIM)
  list(APPEND objc_ASM_SRCS "${_tramp}")
endif()

set(STRICT_APPLE_COMPATIBILITY OFF)
configure_file("${_o}/objc/objc-config.h.in" "${_o}/objc/objc-config.h" @ONLY)
set(OBJC2_INCLUDE_DIR "${_o}")

add_library(objc ${GNUSTEP_LINKAGE}
  ${objc_C_SRCS} ${objc_ASM_SRCS} ${objc_OBJC_SRCS} ${objc_OBJCXX_SRCS} ${objc_CXX_SRCS})
target_include_directories(objc PRIVATE
  "${_o}" "${ROBIN_MAP_SOURCE_DIR}/include")
target_compile_definitions(objc PRIVATE
  GNUSTEP __OBJC_RUNTIME_INTERNAL__=1 __OBJC_BOOL TYPE_DEPENDENT_DISPATCH
  NO_LEGACY EMBEDDED_BLOCKS_RUNTIME
  $<$<CONFIG:Release,MinSizeRel,RelWithDebInfo>:NO_SELECTOR_MISMATCH_WARNINGS>
  $<$<BOOL:${OBJC_OLDABI_COMPAT}>:OLDABI_COMPAT=1>
  $<$<STREQUAL:${GNUSTEP_LINKAGE},STATIC>:OBJC_STATIC>)
target_compile_options(objc PRIVATE
  "$<$<COMPILE_LANGUAGE:OBJC,OBJCXX>:-Wno-gnu-folding-constant;-Wno-deprecated-objc-isa-usage;-Wno-objc-root-class;-fobjc-runtime=gnustep-2.0>"
  "$<$<COMPILE_LANGUAGE:C>:-Xclang;-fexceptions;-Wno-gnu-folding-constant>"
  "$<$<COMPILE_LANGUAGE:CXX,OBJCXX>:-std=c++17>")
if(GS_ARCH_X86 AND NOT WIN32)
  target_compile_options(objc PRIVATE -march=i586)
endif()
if(WIN32)
  if(GS_ARCH_X86)
    target_compile_options(objc PRIVATE "$<$<COMPILE_LANGUAGE:ASM>:-m32>")
  endif()
endif()

# Whether the C++ library declares __cxa_allocate_exception noexcept.
include(CheckCXXSourceCompiles)
check_cxx_source_compiles("
  #include <stdlib.h>
  extern \"C\" {
  __attribute__((weak))
  void *__cxa_allocate_exception(size_t thrown_size) noexcept;
  }
  #include <exception>
  int main() { return 0; }" CXA_ALLOCATE_EXCEPTION_NOEXCEPT_COMPILES)
if(CXA_ALLOCATE_EXCEPTION_NOEXCEPT_COMPILES)
  target_compile_definitions(objc PRIVATE CXA_ALLOCATE_EXCEPTION_SPECIFIER=noexcept)
else()
  target_compile_definitions(objc PRIVATE CXA_ALLOCATE_EXCEPTION_SPECIFIER=)
endif()

set(THREADS_PREFER_PTHREAD_FLAG ON)
find_package(Threads REQUIRED)
if(GNUSTEP_LINKAGE STREQUAL "SHARED")
  target_link_libraries(objc PRIVATE Threads::Threads)
  if(GS_MSVC)
    target_link_libraries(objc PRIVATE ntdll)
  elseif(NOT WIN32)
    target_link_libraries(objc PRIVATE m)
  endif()
  set_target_properties(objc PROPERTIES LINKER_LANGUAGE CXX SOVERSION ${libobjc_VERSION})
else()
  gs_embed_defaultlibs(objc ntdll)
endif()
gs_set_output_name(objc objc)

install(TARGETS objc
  RUNTIME DESTINATION "${GS_BINDIR}"
  LIBRARY DESTINATION "${GS_LIBDIR}"
  ARCHIVE DESTINATION "${GS_LIBDIR}")
if(GNUSTEP_INSTALL_HEADERS)
  install(FILES ${objc_HDRS} "${_o}/objc/objc-config.h"
    DESTINATION include/objc)
  install(FILES "${_o}/Block.h" "${_o}/Block_private.h" DESTINATION include)
endif()
