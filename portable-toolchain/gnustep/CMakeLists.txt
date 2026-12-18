# GNUstep sysroot: libffi, libobjc2 and gnustep-base (Foundation) built with
# CMake only, without autotools, bash or gnustep-make.
#
# One configure builds one variant for one target:
#   GNUSTEP_LINKAGE = SHARED | STATIC   objc and gnustep-base as DLL/.so or static
#   GNUSTEP_CRT     = DLL | STATIC      MSVC targets only: /MD or /MT
# build-gnustep.cmake runs every variant and installs them into one sysroot.
#
# Layout under CMAKE_INSTALL_PREFIX (normally <prefix>/sysroot/gnustep):
#   include/                    headers shared by every target
#   include/<triple>/           GNUstepBase/GSConfig.h for the target
#   lib/<triple>/               /MD (or non-MSVC) libraries
#   lib/<triple>/mt/            /MT libraries
#   bin/<triple>[/mt]/          DLLs and GNUstep.conf (Windows)
#   share/GNUstep/Library/      gnustep-base resources
cmake_minimum_required(VERSION 3.20)

foreach(lang IN ITEMS C CXX)
  set(CMAKE_OBJ${lang}_COMPILER_FORCED ON)
endforeach()
project(gnustep-sysroot C CXX ASM)

if(NOT CMAKE_C_COMPILER_ID MATCHES "Clang" OR
   CMAKE_C_COMPILER_FRONTEND_VARIANT STREQUAL "MSVC")
  message(FATAL_ERROR "Use clang with the GNU command line (not clang-cl).")
endif()

# CMake maps the MSVC runtime selection for C and C++ only; reuse it for ObjC.
foreach(lang IN ITEMS C CXX)
  foreach(rt IN ITEMS MultiThreaded MultiThreadedDLL MultiThreadedDebug MultiThreadedDebugDLL)
    set(CMAKE_OBJ${lang}_COMPILE_OPTIONS_MSVC_RUNTIME_LIBRARY_${rt}
        ${CMAKE_${lang}_COMPILE_OPTIONS_MSVC_RUNTIME_LIBRARY_${rt}})
  endforeach()
endforeach()
# CMake has no Windows platform file for ObjC and falls back to Platform/Windows,
# which resets library naming to the MSVC style (-lws2_32.lib, objc.lib) even
# for MinGW. Keep the naming that C and C++ already set up.
set(_gs_naming_vars
  CMAKE_STATIC_LIBRARY_PREFIX CMAKE_STATIC_LIBRARY_SUFFIX
  CMAKE_SHARED_LIBRARY_PREFIX CMAKE_SHARED_LIBRARY_SUFFIX
  CMAKE_IMPORT_LIBRARY_PREFIX CMAKE_IMPORT_LIBRARY_SUFFIX
  CMAKE_LINK_LIBRARY_SUFFIX CMAKE_DL_LIBS
  CMAKE_FIND_LIBRARY_PREFIXES CMAKE_FIND_LIBRARY_SUFFIXES)
foreach(v IN LISTS _gs_naming_vars)
  set(_gs_saved_${v} "${${v}}")
endforeach()
enable_language(OBJC OBJCXX)
foreach(v IN LISTS _gs_naming_vars)
  set(${v} "${_gs_saved_${v}}")
endforeach()
# The forced ObjC compilers are not identified, so CMake may pass them no
# --target (MSVC targets) and no depfile flags (headers such as GSConfig.h
# would then not trigger rebuilds); use what C and C++ use.
foreach(lang IN ITEMS C CXX)
  foreach(v IN ITEMS CMAKE_@_COMPILE_OPTIONS_TARGET CMAKE_DEPFILE_FLAGS_@)
    string(REPLACE "@" "OBJ${lang}" _to "${v}")
    string(REPLACE "@" "${lang}" _from "${v}")
    if(NOT ${_to})
      set(${_to} "${${_from}}")
    endif()
  endforeach()
endforeach()
# ASM with clang for MSVC targets also gets no depfile flags (libffi's .S
# files include fficonfig.h).
if(NOT CMAKE_DEPFILE_FLAGS_ASM)
  set(CMAKE_DEPFILE_FLAGS_ASM "${CMAKE_DEPFILE_FLAGS_C}")
endif()
# This toolchain's clang uses an installed GNUstep sysroot for Objective-C by
# default; the libraries are built from source here, without it.
include(CheckOBJCCompilerFlag)
check_objc_compiler_flag(-no-gnustep-sysroot GS_HAVE_NO_GNUSTEP_SYSROOT)
if(GS_HAVE_NO_GNUSTEP_SYSROOT)
  add_compile_options("$<$<COMPILE_LANGUAGE:OBJC,OBJCXX>:-no-gnustep-sysroot>")
  add_link_options(-no-gnustep-sysroot)
endif()
if(MINGW)
  set(CMAKE_OBJCXX_IMPLICIT_INCLUDE_DIRECTORIES ${CMAKE_CXX_IMPLICIT_INCLUDE_DIRECTORIES})
endif()

set(LIBFFI_SOURCE_DIR "" CACHE PATH "libffi source tree")
set(LIBOBJC2_SOURCE_DIR "" CACHE PATH "libobjc2 source tree")
set(ROBIN_MAP_SOURCE_DIR "" CACHE PATH "tsl robin-map source tree")
set(GNUSTEP_BASE_SOURCE_DIR "" CACHE PATH "gnustep-base (libs-base) source tree")
set(GNUSTEP_TRIPLE "" CACHE STRING "Target triple used for lib/<triple> (clang's normalized triple)")
set(GNUSTEP_LINKAGE SHARED CACHE STRING "SHARED or STATIC")
set(GNUSTEP_CRT DLL CACHE STRING "MSVC CRT: DLL (/MD) or STATIC (/MT)")
set_property(CACHE GNUSTEP_LINKAGE PROPERTY STRINGS SHARED STATIC)
set_property(CACHE GNUSTEP_CRT PROPERTY STRINGS DLL STATIC)
option(GNUSTEP_INSTALL_HEADERS "Install headers and resources" ON)

foreach(v LIBFFI_SOURCE_DIR LIBOBJC2_SOURCE_DIR ROBIN_MAP_SOURCE_DIR GNUSTEP_BASE_SOURCE_DIR GNUSTEP_TRIPLE)
  if(NOT ${v})
    message(FATAL_ERROR "${v} is required.")
  endif()
endforeach()
if(NOT GNUSTEP_LINKAGE MATCHES "^(SHARED|STATIC)$")
  message(FATAL_ERROR "GNUSTEP_LINKAGE must be SHARED or STATIC.")
endif()
if(NOT GNUSTEP_CRT MATCHES "^(DLL|STATIC)$")
  message(FATAL_ERROR "GNUSTEP_CRT must be DLL or STATIC.")
endif()

set(GS_MSVC OFF)
if(WIN32 AND NOT MINGW)
  set(GS_MSVC ON)
endif()

# MSVC targets: the same CRT for every language, including ObjC and assembly.
set(GS_LIB_SUBDIR "")
if(GS_MSVC)
  if(GNUSTEP_CRT STREQUAL "STATIC")
    set(CMAKE_MSVC_RUNTIME_LIBRARY MultiThreaded)
    set(GS_LIB_SUBDIR "/mt")
  else()
    set(CMAKE_MSVC_RUNTIME_LIBRARY MultiThreadedDLL)
  endif()
elseif(GNUSTEP_CRT STREQUAL "STATIC")
  message(FATAL_ERROR "GNUSTEP_CRT=STATIC applies to MSVC targets only.")
endif()

set(GS_LIBDIR "lib/${GNUSTEP_TRIPLE}${GS_LIB_SUBDIR}")
if(WIN32)
  set(GS_BINDIR "bin/${GNUSTEP_TRIPLE}${GS_LIB_SUBDIR}")
else()
  set(GS_BINDIR "${GS_LIBDIR}")
endif()
set(GS_ARCH_INCDIR "include/${GNUSTEP_TRIPLE}")

# Keep build paths out of the libraries (__FILE__ in gnustep-base's warnings,
# debug info): name each tree after its project.
foreach(p IN ITEMS "LIBFFI_SOURCE_DIR=libffi" "LIBOBJC2_SOURCE_DIR=libobjc2"
                   "ROBIN_MAP_SOURCE_DIR=robin-map"
                   "GNUSTEP_BASE_SOURCE_DIR=libs-base"
                   "CMAKE_BINARY_DIR=build")
  string(REGEX MATCH "^[^=]+" _v "${p}")
  string(REGEX REPLACE "^[^=]+=" "" _n "${p}")
  file(REAL_PATH "${${_v}}" _d)
  add_compile_options("-ffile-prefix-map=${_d}=${_n}")
  if(NOT _d STREQUAL "${${_v}}")
    add_compile_options("-ffile-prefix-map=${${_v}}=${_n}")
  endif()
endforeach()

set(CMAKE_POSITION_INDEPENDENT_CODE ON)
set(CMAKE_C_VISIBILITY_PRESET default)

# Static libraries on MSVC targets use the lib prefix (libobjc.lib) so they can
# sit next to the import library (objc.lib), as libc++ does.
function(gs_set_output_name target base)
  get_target_property(type ${target} TYPE)
  if(GS_MSVC AND type STREQUAL "STATIC_LIBRARY")
    set_target_properties(${target} PROPERTIES OUTPUT_NAME "lib${base}")
  else()
    set_target_properties(${target} PROPERTIES OUTPUT_NAME "${base}")
  endif()
endfunction()

# Record the Windows libraries a static library needs, so programs that link
# it statically need no extra -l options: every object carries /DEFAULTLIB
# (an object of its own would not be pulled from the archive).
function(gs_embed_defaultlibs target)
  if(NOT WIN32)
    return()
  endif()
  foreach(l IN LISTS ARGN)
    target_compile_options(${target} PRIVATE
      "$<$<NOT:$<COMPILE_LANGUAGE:ASM>>:-Xclang=--dependent-lib=${l}>")
  endforeach()
endfunction()

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
include(libffi)
include(libobjc2)
include(gnustep-base)

# License texts of everything that ends up in the libraries.
if(GNUSTEP_INSTALL_HEADERS)
  set(_gs_lic share/GNUstep/licenses)
  install(FILES "${LIBFFI_SOURCE_DIR}/LICENSE" DESTINATION ${_gs_lic}/libffi)
  install(FILES "${LIBOBJC2_SOURCE_DIR}/COPYING" DESTINATION ${_gs_lic}/libobjc2)
  install(FILES "${ROBIN_MAP_SOURCE_DIR}/LICENSE" DESTINATION ${_gs_lic}/robin-map)
  install(FILES "${GNUSTEP_BASE_SOURCE_DIR}/COPYING.LIB" DESTINATION ${_gs_lic}/gnustep-base)
endif()
