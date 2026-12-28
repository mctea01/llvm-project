# GNUstep sysroot: libffi, libobjc2 and gnustep-base (Foundation) built with
# CMake only, without autotools, bash or gnustep-make.  Optional, off by
# default (GNUSTEP_WITH_*): libxml2, libxslt, zlib, libdispatch and libcurl
# for gnustep-base, gnustep-corebase (CoreFoundation), and gnustep-gui with
# gnustep-back (AppKit).
#
# One configure builds one variant for one target:
#   GNUSTEP_LINKAGE = SHARED | STATIC   objc and gnustep-base as DLL/.so or static
#   GNUSTEP_CRT     = DLL | STATIC      MSVC targets only: /MD or /MT
# build-gnustep.cmake runs every variant and installs them into one sysroot.
#
# Layout under CMAKE_INSTALL_PREFIX (normally <prefix>/sysroot/gnustep):
#   include/                    headers shared by every target
#   include/<triple>/           GNUstepBase/GSConfig.h for the target (and
#                               dispatch/, os/, CoreFoundation/CFBase.h)
#   lib/<triple>/               /MD (or non-MSVC) libraries
#   lib/<triple>/mt/            /MT libraries
#   bin/<triple>[/mt]/          gdnc and the other tools; on Windows also the
#                               DLLs, GNUstep.conf and Library/ (the bundles
#                               of gnustep-gui, with GNUSTEP_WITH_GUI)
#   share/GNUstep/Library/      gnustep-base and gnustep-gui resources
#   share/GNUstep/Makefiles/    gnustep-make (GNUSTEP_WITH_MAKE)
#   Local/<triple>[/mt]/        what projects built with gnustep-make install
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
option(GNUSTEP_REPLACE_ARCH_HEADERS
  "Replace include/<triple> headers installed by another variant" ON)
option(GNUSTEP_WITH_ZLIB "gnustep-base: zlib (NSData gzip, GSZlib)" OFF)
option(GNUSTEP_WITH_LIBXML2 "gnustep-base: libxml2 (NSXML*, GSXML)" OFF)
option(GNUSTEP_WITH_LIBXSLT "gnustep-base: libxslt (GSXSLT; needs libxml2)" OFF)
option(GNUSTEP_WITH_LIBDISPATCH "gnustep-base: libdispatch (GCD, NSOperationQueue)" OFF)
option(GNUSTEP_WITH_LIBCURL "gnustep-base: libcurl (NSURLSession; needs libdispatch)" OFF)
option(GNUSTEP_WITH_COREBASE "gnustep-corebase (CoreFoundation)" OFF)
option(GNUSTEP_WITH_TOOLS "gnustep-base's command line tools (plmerge, defaults, autogsdoc, ...)" OFF)
option(GNUSTEP_WITH_MAKE "gnustep-make: the makefiles for GNUmakefile projects, gnustep-config" OFF)
set(GNUSTEP_MAKE_SOURCE_DIR "" CACHE PATH "gnustep-make (tools-make) source tree")
option(GNUSTEP_WITH_GUI "gnustep-gui and gnustep-back (AppKit)" OFF)
set(GNUSTEP_GUI_BACKEND auto CACHE STRING
  "gnustep-back: auto (Windows: winlib, elsewhere: cairo on X11) or headless")
set_property(CACHE GNUSTEP_GUI_BACKEND PROPERTY STRINGS auto headless)
set(GNUSTEP_DEPS_PREFIX "" CACHE PATH
  "Prefix with the optional C libraries for this variant (build-gnustep.cmake)")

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
if(GNUSTEP_WITH_LIBXSLT AND NOT GNUSTEP_WITH_LIBXML2)
  message(FATAL_ERROR "GNUSTEP_WITH_LIBXSLT needs GNUSTEP_WITH_LIBXML2.")
endif()
if(GNUSTEP_WITH_LIBCURL AND NOT GNUSTEP_WITH_LIBDISPATCH)
  message(FATAL_ERROR "GNUSTEP_WITH_LIBCURL needs GNUSTEP_WITH_LIBDISPATCH (NSURLSession).")
endif()
if(GNUSTEP_WITH_COREBASE AND DEFINED GNUSTEP_ICU AND NOT GNUSTEP_ICU)
  message(FATAL_ERROR "GNUSTEP_WITH_COREBASE needs GNUSTEP_ICU (gnustep-corebase "
    "does not build without ICU).")
endif()
if(GNUSTEP_WITH_GUI AND NOT GNUSTEP_WITH_ZLIB)
  message(FATAL_ERROR "GNUSTEP_WITH_GUI needs GNUSTEP_WITH_ZLIB (libpng and libtiff use it).")
endif()
# NSStoryboard.m and GSStoryboardTransform.m use NSXMLElement unconditionally;
# gnustep-base has the NSXML classes only with libxml2.
if(GNUSTEP_WITH_GUI AND NOT GNUSTEP_WITH_LIBXML2)
  message(FATAL_ERROR "GNUSTEP_WITH_GUI needs GNUSTEP_WITH_LIBXML2 (gnustep-gui uses NSXMLElement).")
endif()
if(NOT GNUSTEP_GUI_BACKEND MATCHES "^(auto|headless)$")
  message(FATAL_ERROR "GNUSTEP_GUI_BACKEND must be auto or headless.")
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
# The tools of a target (with GNUSTEP_WITH_GUI), and the GNUstep library
# domain for what differs per target and CRT (the gnustep-back bundle):
# GNUstep.conf names them (gnustep-base.cmake).
set(GS_TOOLDIR "bin/${GNUSTEP_TRIPLE}${GS_LIB_SUBDIR}")
set(GS_ARCH_LIBRARY "${GS_BINDIR}/Library")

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

# The DLL of a GNUstep library is <name>-<major>_<minor>.dll, as gnustep-make
# names it: NSBundle takes the library's name and version from it.  The import
# library has the plain name.
function(gs_set_dll_name target base interface)
  if(WIN32)
    string(REPLACE "." "_" v "${interface}")
    set_target_properties(${target} PROPERTIES PREFIX ""
      RUNTIME_OUTPUT_NAME "${base}-${v}" ARCHIVE_OUTPUT_NAME "${base}")
    if(MINGW)
      set_target_properties(${target} PROPERTIES IMPORT_PREFIX "lib")
    endif()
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

# Always with LF: file(WRITE) writes CR LF on Windows, which sh does not take.
# file(CONFIGURE) leaves a file that would not change alone; GS_AT keeps the
# "@" of the text.
function(gs_write_if_changed file text)
  set(GS_AT "@")
  string(REPLACE "@" "@GS_AT@" text "${text}")
  file(CONFIGURE OUTPUT "${file}" CONTENT "${text}" @ONLY NEWLINE_STYLE UNIX)
endfunction()

# A header of include/<triple>/<subdir>, which every variant of the target
# shares: replaced by the first variant of a build (GNUSTEP_REPLACE_ARCH_HEADERS),
# and checked by the others, which must not change it.
function(gs_install_arch_header file subdir)
  get_filename_component(name "${file}" NAME)
  set(dir "${GS_ARCH_INCDIR}/${subdir}")
  # A string, not ON/OFF: install scripts run without policy CMP0012, where
  # if() takes a boolean constant for a variable name.
  set(check 1)
  if(GNUSTEP_REPLACE_ARCH_HEADERS)
    set(check 0)
  endif()
  install(CODE "
    set(_dst \"\$ENV{DESTDIR}\${CMAKE_INSTALL_PREFIX}/${dir}/${name}\")
    set(_new \"\")
    set(_old \"\")
    file(READ \"${file}\" _new)
    if(EXISTS \"\${_dst}\")
      file(READ \"\${_dst}\" _old)
    endif()
    if(\"${check}\" STREQUAL \"1\" AND EXISTS \"\${_dst}\" AND
       NOT _old STREQUAL _new)
      message(FATAL_ERROR \"${dir}/${name} was installed by another variant \"
        \"of ${GNUSTEP_TRIPLE} with different options.  Every variant of a \"
        \"target shares it: build them with the same options (build-gnustep.cmake \"
        \"does), or set GNUSTEP_REPLACE_ARCH_HEADERS to replace it.\")
    endif()
    file(INSTALL DESTINATION \"\${CMAKE_INSTALL_PREFIX}/${dir}\" TYPE FILE
      FILES \"${file}\")")
endfunction()

list(APPEND CMAKE_MODULE_PATH "${CMAKE_CURRENT_SOURCE_DIR}/cmake")
include(libffi)
include(libobjc2)
include(gnustep-deps)
if(GNUSTEP_WITH_LIBDISPATCH)
  include(libdispatch)
endif()
include(gnustep-base)
if(GNUSTEP_WITH_COREBASE)
  include(gnustep-corebase)
endif()
if(GNUSTEP_WITH_GUI)
  include(gnustep-gui)
  include(gnustep-back)
  if(GNUSTEP_LINKAGE STREQUAL "SHARED")
    include(gnustep-gui-bundles)
  endif()
endif()
# The tools link the shared libraries; a static-only build has none.
if(GNUSTEP_LINKAGE STREQUAL "SHARED")
  include(gnustep-base-tools)
endif()
if(GNUSTEP_WITH_MAKE)
  include(gnustep-make)
endif()

# License texts of everything that ends up in the libraries.
if(GNUSTEP_INSTALL_HEADERS)
  set(_gs_lic share/GNUstep/licenses)
  install(FILES "${LIBFFI_SOURCE_DIR}/LICENSE" DESTINATION ${_gs_lic}/libffi)
  install(FILES "${LIBOBJC2_SOURCE_DIR}/COPYING" DESTINATION ${_gs_lic}/libobjc2)
  install(FILES "${ROBIN_MAP_SOURCE_DIR}/LICENSE" DESTINATION ${_gs_lic}/robin-map)
  install(FILES "${GNUSTEP_BASE_SOURCE_DIR}/COPYING.LIB" DESTINATION ${_gs_lic}/gnustep-base)
  gs_deps_licenses("${_gs_lic}")
endif()
