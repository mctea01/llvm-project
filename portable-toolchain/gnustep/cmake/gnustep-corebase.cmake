# gnustep-corebase (CoreFoundation) built without configure or gnustep-make.
#
# The file lists come from upstream's Source/GNUmakefile.in, config.h from the
# checks in configure.ac, and CFBase.h from Headers/CoreFoundation/CFBase.h.in
# with the values configure substitutes.  It needs ICU, which gnustep-base
# finds (configure: -licu on Windows, icu-i18n elsewhere).  CFRunLoop needs pthread
# and poll; configure must be run with --disable-cfrunloop on Windows, and
# that is what happens here.  libdispatch is not used: configure looks for
# dispatch_get_main_queue_eventfd_np, which swift-corelibs-libdispatch does
# not have, so HAVE_LIBDISPATCH stays undefined, as with configure.
set(GSCB "${GNUSTEP_COREBASE_SOURCE_DIR}")
if(NOT GSCB OR NOT EXISTS "${GSCB}/Source/CFBase.c")
  message(FATAL_ERROR "gnustep-corebase sources not found in '${GSCB}' "
    "(GNUSTEP_COREBASE_SOURCE_DIR).")
endif()
if(NOT GS_HAVE_ICU)
  message(FATAL_ERROR "gnustep-corebase needs ICU (GNUSTEP_ICU=ON with the "
    "system's ICU: icu.dll and icu.h on Windows, libicu elsewhere).")
endif()
set(GSCB_GEN "${CMAKE_CURRENT_BINARY_DIR}/gnustep-corebase")
file(MAKE_DIRECTORY "${GSCB_GEN}/CoreFoundation")

# configure --with-zoneinfo.  Upstream bakes in the build machine's directory;
# a sysroot uses the target's, /usr/share/zoneinfo on Linux.  Windows has none:
# CFTimeZoneCreateWithName then finds no zone unless this names a directory
# that exists on the machine running the program (NSTimeZone, from
# gnustep-base, has its own zone files and is not affected).
set(GNUSTEP_COREBASE_ZONEINFO "/usr/share/zoneinfo" CACHE STRING
  "gnustep-corebase: directory of the time zone files on the target")

# --- Version and file lists ---------------------------------------------------
file(STRINGS "${GSCB}/Version" _ver REGEX "^[A-Z_]+=[0-9]")
foreach(l IN LISTS _ver)
  if(l MATCHES "^([A-Z_]+)=(.*)$")
    set("GSCB_${CMAKE_MATCH_1}" "${CMAKE_MATCH_2}")
  endif()
endforeach()
set(GSCB_VERSION "${GSCB_MAJOR_VERSION}.${GSCB_MINOR_VERSION}")

set(GSMK__NAMES "")
gs_make_set(GNUSTEP_TARGET_OS ${GS_TARGET_OS})
gs_make_read("${GSCB}/Source/GNUmakefile.in")
gs_make_words(gscb_c libgnustep-corebase_C_FILES)
gs_make_words(gscb_objc libgnustep-corebase_OBJC_FILES)
gs_make_words(gscb_headers libgnustep-corebase_HEADER_FILES)
list(TRANSFORM gscb_c PREPEND "${GSCB}/Source/")
list(TRANSFORM gscb_objc PREPEND "${GSCB}/Source/")

# CFRuntime.c defines DllMain for MSVC targets, which only calls CFInitialize
# (a constructor already).  A static library must not define it: gnustep-base
# defines one too, and the program links both whole.  Static MSVC builds use
# a copy without it; #line keeps the original name and line numbers.
if(GS_MSVC AND GNUSTEP_LINKAGE STREQUAL "STATIC")
  file(MAKE_DIRECTORY "${GSCB_GEN}/Source")
  file(READ "${GSCB}/Source/CFRuntime.c" _src)
  if(NOT _src MATCHES "#if defined\\(_MSC_VER\\)(\r?\n)#include <windows\\.h>(\r?\n)(\r?\n)WinBOOL(\r?\n)DllMain ")
    message(FATAL_ERROR "CFRuntime.c: DllMain not found")
  endif()
  string(REGEX REPLACE "#if defined\\(_MSC_VER\\)((\r?\n)#include <windows\\.h>(\r?\n)(\r?\n)WinBOOL(\r?\n)DllMain )"
    "#if 0 /* static library: no DllMain */\\1" _src "${_src}")
  gs_write_if_changed("${GSCB_GEN}/Source/CFRuntime.c"
    "#line 1 \"${GSCB}/Source/CFRuntime.c\"\n${_src}")
  list(REMOVE_ITEM gscb_c "${GSCB}/Source/CFRuntime.c")
  list(APPEND gscb_c "${GSCB_GEN}/Source/CFRuntime.c")
endif()
if(NOT gscb_c OR NOT gscb_objc OR NOT gscb_headers)
  message(FATAL_ERROR "gnustep-corebase: no file lists in Source/GNUmakefile.in")
endif()

# --- config.h -------------------------------------------------------------------
# In a function, so the GS_CFG_* values of gnustep-base's config.h stay as
# they are.
function(gscb_write_config_h)
  gs_cfg_read_template("${GSCB}/Source/config.h.in")
  foreach(n IN LISTS GS_CFG_NAMES)
    unset(GS_CFG_${n})
  endforeach()
  set(CMAKE_REQUIRED_LIBRARIES "")
  set(CMAKE_REQUIRED_DEFINITIONS "")
  gs_cfg_generic_checks()

  # GS_CHECK_DATA_MODEL: the sizes of char, short, int, long, long long and
  # void *, in that order.
  set(dm "")
  foreach(p "CHAR|char" "SHORT|short" "INT|int" "LONG|long"
            "LONG_LONG|long long" "VOID_P|void *" "DOUBLE|double"
            "LONG_DOUBLE|long double")
    string(FIND "${p}" "|" i)
    string(SUBSTRING "${p}" 0 ${i} id)
    math(EXPR i "${i} + 1")
    string(SUBSTRING "${p}" ${i} -1 t)
    check_type_size("${t}" GSCB_SIZEOF_${id})
    if(NOT GSCB_SIZEOF_${id})
      message(FATAL_ERROR "Cannot find sizeof(${t}).")
    endif()
    gs_cfg_set(SIZEOF_${id} ${GSCB_SIZEOF_${id}})
    if(NOT t MATCHES "double")
      string(APPEND dm "${GSCB_SIZEOF_${id}}")
    endif()
  endforeach()
  if(dm STREQUAL "122484")
    set(model LP32)
  elseif(dm STREQUAL "124484")
    set(model ILP32)
  elseif(dm STREQUAL "124488")
    set(model LLP64)
  elseif(dm STREQUAL "124888")
    set(model LP64)
  else()
    message(FATAL_ERROR "gnustep-corebase: unknown data model (${dm}).")
  endif()
  set(GSCB_DATA_MODEL ${model} PARENT_SCOPE)
  gs_cfg_set(DATA_MODEL DATA_MODEL_${model})

  gs_cfg_set(STDC_HEADERS 1)
  foreach(p BUGREPORT NAME STRING TARNAME URL VERSION)
    gs_cfg_set(PACKAGE_${p} "\"\"")
  endforeach()
  # Toll-free bridging with the libobjc2 built here.
  gs_cfg_set(HAVE_OBJC_RUNTIME_H 1)
  if(NOT WIN32)
    check_library_exists(m modf "" GSCB_HAVE_LIBM)
    if(GSCB_HAVE_LIBM)
      gs_cfg_set(HAVE_LIBM 1)
    endif()
  endif()
  # CFRunLoop: the headers and pthread_join; never on Windows (configure
  # --disable-cfrunloop).
  if(NOT WIN32)
    set(ok TRUE)
    foreach(n HAVE_UNISTD_H HAVE_FCNTL_H HAVE_POLL_H HAVE_LIMITS_H HAVE_PTHREAD_H)
      if(NOT GS_CFG_${n})
        set(ok FALSE)
      endif()
    endforeach()
    if(ok)
      gs_cfg_set(HAVE_CFRUNLOOP_SUPPORT 1)
    endif()
  endif()
  # ICU, as gnustep-base found it.
  if(GS_HAVE_ICU)
    gs_cfg_set(HAVE_ICU 1)
    if(WIN32)
      gs_cfg_set(HAVE_ICU_H 1)
    else()
      foreach(h ucal uchar ucnv ucol ucurr udat udatpg uloc ulocdata unorm2
                unum usearch uset ustring utrans)
        string(TOUPPER "${h}" H)
        check_include_file("unicode/${h}.h" GS_CHK_ICU_${H})
        if(NOT GS_CHK_ICU_${H})
          message(FATAL_ERROR "gnustep-corebase: ICU header unicode/${h}.h not found.")
        endif()
        gs_cfg_set(HAVE_UNICODE_${H}_H 1)
      endforeach()
    endif()
  endif()
  # configure finds the header; the library lacks
  # dispatch_get_main_queue_eventfd_np (see the top of this file).
  if(GNUSTEP_WITH_LIBDISPATCH)
    gs_cfg_set(HAVE_DISPATCH_DISPATCH_H 1)
  endif()
  gs_cfg_set(TZDIR "\"${GNUSTEP_COREBASE_ZONEINFO}\"")
  gs_cfg_write_config_h("${GSCB}/Source/config.h.in" "${GSCB_GEN}/config.h")
  set(GSCB_HAVE_CFRUNLOOP "${GS_CFG_HAVE_CFRUNLOOP_SUPPORT}" PARENT_SCOPE)
endfunction()
gscb_write_config_h()

# --- CFBase.h ---------------------------------------------------------------------
file(READ "${GSCB}/Headers/CoreFoundation/CFBase.h.in" _cfb)
# configure.ac: AC_C_BIGENDIAN; every supported target is little endian.
set(_gscb_subst
  "WORDS_BIGENDIAN_DEFINE|#define __LITTLE_ENDIAN__ 1"
  "SINT8_T|signed char" "UINT8_T|unsigned char"
  "SINT16_T|signed short" "UINT16_T|unsigned short"
  "SINT64_T|signed long long" "UINT64_T|unsigned long long")
if(GSCB_DATA_MODEL STREQUAL "LP32")
  list(APPEND _gscb_subst "SINT32_T|signed long" "UINT32_T|unsigned long"
    "SINTPTR_T|signed long" "UINTPTR_T|unsigned long")
elseif(GSCB_DATA_MODEL STREQUAL "ILP32")
  list(APPEND _gscb_subst "SINT32_T|signed int" "UINT32_T|unsigned int"
    "SINTPTR_T|signed int" "UINTPTR_T|unsigned int")
elseif(GSCB_DATA_MODEL STREQUAL "LLP64")
  list(APPEND _gscb_subst "SINT32_T|signed int" "UINT32_T|unsigned int"
    "SINTPTR_T|signed long long" "UINTPTR_T|unsigned long long")
else()
  list(APPEND _gscb_subst "SINT32_T|signed int" "UINT32_T|unsigned int"
    "SINTPTR_T|signed long" "UINTPTR_T|unsigned long")
endif()
foreach(p IN LISTS _gscb_subst)
  string(FIND "${p}" "|" _i)
  string(SUBSTRING "${p}" 0 ${_i} _k)
  math(EXPR _i "${_i} + 1")
  string(SUBSTRING "${p}" ${_i} -1 _v)
  string(REPLACE "@GS_${_k}@" "${_v}" _cfb "${_cfb}")
endforeach()
if(_cfb MATCHES "@[A-Z_]+@")
  message(FATAL_ERROR "gnustep-corebase: CFBase.h.in has an unknown substitution "
    "(${CMAKE_MATCH_0}).")
endif()
# Upstream's CF_EXPORT is dllimport on Windows except while building the DLL,
# which a static library cannot use.  Static libraries of this sysroot are
# compiled, and used (clang's driver passes it), with OBJC_STATIC: there
# CF_EXPORT is a plain declaration.  Every variant of a target shares
# CFBase.h, so this is a test in the header, not a substitution.
set(_from "#if defined(_WIN32)\n#if defined(BUILDING_SELF)")
set(_to "#if defined(_WIN32) && defined(OBJC_STATIC)
#if defined(__cplusplus)
#define CF_EXPORT extern \"C\"
#else
#define CF_EXPORT extern
#endif
#elif defined(_WIN32)
#if defined(BUILDING_SELF)")
string(FIND "${_cfb}" "${_from}" _i)
if(_i LESS 0)
  message(FATAL_ERROR "gnustep-corebase: CF_EXPORT block not found in CFBase.h.in.")
endif()
string(REPLACE "${_from}" "${_to}" _cfb "${_cfb}")
gs_write_if_changed("${GSCB_GEN}/CoreFoundation/CFBase.h" "${_cfb}")

# --- The library ------------------------------------------------------------------
add_library(gnustep-corebase ${GNUSTEP_LINKAGE} ${gscb_c} ${gscb_objc})
gs_set_output_name(gnustep-corebase gnustep-corebase)
target_include_directories(gnustep-corebase PRIVATE
  "${GSCB_GEN}" "${GSCB}/Source" "${GSCB}/Headers"
  "${GSB_GEN}" "${GSB}/Headers" "${OBJC2_INCLUDE_DIR}")
# gnustep-make's flags for a library of the ng-gnu-gnu combo, and
# ADDITIONAL_*FLAGS from Source/GNUmakefile.in.
target_compile_definitions(gnustep-corebase PRIVATE
  BUILDING_SELF GNUSTEP GNUSTEP_BASE_LIBRARY=1 GNUSTEP_RUNTIME=1
  _NONFRAGILE_ABI=1 _NATIVE_OBJC_EXCEPTIONS)
if(GNUSTEP_LINKAGE STREQUAL "SHARED")
  if(WIN32)
    target_compile_definitions(gnustep-corebase PRIVATE GNUSTEP_WITH_DLL)
  endif()
else()
  target_compile_definitions(gnustep-corebase PRIVATE OBJC_STATIC)
endif()
target_compile_options(gnustep-corebase PRIVATE
  -fno-strict-aliasing -fexceptions -fblocks
  "$<$<COMPILE_LANGUAGE:OBJC,OBJCXX>:-fobjc-exceptions>"
  -fobjc-runtime=gnustep-2.2 -fconstant-string-class=NSConstantString
  -Wno-import)
if(GNUSTEP_LINKAGE STREQUAL "STATIC" AND WIN32)
  target_compile_options(gnustep-corebase PRIVATE -static-libclosure)
endif()
if(NOT WIN32)
  target_compile_options(gnustep-corebase PRIVATE -pthread)
endif()
# gnustep-base and libobjc2: a static program gets them from clang's driver.
target_link_libraries(gnustep-corebase PRIVATE gnustep-base objc)
set(GSCB_SYSTEM_LIBS ${GSB_ICU_LIBS})
if(WIN32)
  list(APPEND GSCB_SYSTEM_LIBS ws2_32)
else()
  if(GS_CFG_HAVE_LIBM OR GSCB_HAVE_LIBM)
    list(APPEND GSCB_SYSTEM_LIBS m)
  endif()
  if(GSCB_HAVE_CFRUNLOOP)
    list(APPEND GSCB_SYSTEM_LIBS Threads::Threads)
  endif()
endif()
gs_deps_link(gnustep-corebase ${GSCB_SYSTEM_LIBS})
if(GNUSTEP_LINKAGE STREQUAL "SHARED")
  gs_deps_rpath(gnustep-corebase)
  set_target_properties(gnustep-corebase PROPERTIES
    VERSION ${GSCB_VERSION} SOVERSION ${GSCB_MAJOR_VERSION})
  if(WIN32)
    set_target_properties(gnustep-corebase PROPERTIES LINKER_LANGUAGE CXX)
  endif()
  if(MINGW)
    set_target_properties(gnustep-corebase PROPERTIES PREFIX "lib")
  endif()
endif()

install(TARGETS gnustep-corebase
  RUNTIME DESTINATION "${GS_BINDIR}"
  LIBRARY DESTINATION "${GS_LIBDIR}"
  ARCHIVE DESTINATION "${GS_LIBDIR}")

gs_install_arch_header("${GSCB_GEN}/CoreFoundation/CFBase.h" CoreFoundation)
# All of corebase's headers go to the target's include directory, not the
# shared one: gnustep-base's NSRunLoop.h and Foundation.h include
# CoreFoundation/CFRunLoop.h and CoreFoundation.h when __has_include finds
# them, which must not happen for a target built without corebase.  The
# shared include/CoreFoundation keeps only gnustep-base's CFCGTypes.h.
list(REMOVE_ITEM gscb_headers CFBase.h)
list(TRANSFORM gscb_headers PREPEND "${GSCB}/Headers/CoreFoundation/")
install(FILES ${gscb_headers} DESTINATION "${GS_ARCH_INCDIR}/CoreFoundation")
if(GNUSTEP_INSTALL_HEADERS)
  install(FILES "${GSCB}/COPYING.LIB"
    DESTINATION share/GNUstep/licenses/gnustep-corebase)
endif()
