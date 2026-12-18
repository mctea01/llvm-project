# gnustep-back built without configure or gnustep-make, and the tools that
# come with the GUI libraries: gdnc (gnustep-base), make_services
# (gnustep-gui) and gpbs (gnustep-back).
#
# GNUSTEP_GUI_BACKEND:
#   auto      configure's default: win32 server with winlib graphics on
#             Windows, x11 server with cairo graphics elsewhere.  X11, Xft,
#             fontconfig, freetype and cairo are the system's (cairo has no
#             CMake build, so it is not built here).
#   headless  configure --enable-server=headless --enable-graphics=headless:
#             no window system, for programs that draw off screen only.
#
# Shared variant: a bundle, as gnustep-make builds it by default, in the
# library domain of this target and CRT (GS_ARCH_LIBRARY, which GNUstep.conf
# names as the network domain): Library/Bundles/libgnustep-back-<NNN>.bundle.
# Static variant: libgnustep-back.a (libgnustep-back.lib), which clang's
# driver links after a static gnustep-gui (upstream's library mode).
include(CheckIncludeFile)
include(CheckIncludeFiles)
include(CheckFunctionExists)
include(CheckLibraryExists)

set(GSBK "${GNUSTEP_BACK_SOURCE_DIR}")
if(NOT GSBK OR NOT EXISTS "${GSBK}/Source/GSBackend.m")
  message(FATAL_ERROR "gnustep-back sources not found in '${GSBK}' "
    "(GNUSTEP_BACK_SOURCE_DIR).")
endif()
set(GSBK_GEN "${CMAKE_CURRENT_BINARY_DIR}/gnustep-back")
file(MAKE_DIRECTORY "${GSBK_GEN}")

file(STRINGS "${GSBK}/Version" _ver REGEX "^[A-Z_]+=[0-9]")
foreach(l IN LISTS _ver)
  if(l MATCHES "^([A-Z_]+)=(.*)$")
    set("GSBK_${CMAKE_MATCH_1}" "${CMAKE_MATCH_2}")
  endif()
endforeach()
set(GSBK_VERSION
  "${GSBK_GNUSTEP_BACK_MAJOR_VERSION}.${GSBK_GNUSTEP_BACK_MINOR_VERSION}.${GSBK_GNUSTEP_BACK_SUBMINOR_VERSION}")

if(GNUSTEP_GUI_BACKEND STREQUAL "headless")
  set(GSBK_SERVER headless)
  set(GSBK_GRAPHICS headless)
elseif(WIN32)
  set(GSBK_SERVER win32)
  set(GSBK_GRAPHICS winlib)
else()
  set(GSBK_SERVER x11)
  set(GSBK_GRAPHICS cairo)
endif()
message(STATUS "gnustep-back: server ${GSBK_SERVER}, graphics ${GSBK_GRAPHICS}")

# --- System libraries (configure.ac) ---------------------------------------------
set(GSBK_LIBS "")
set(GSBK_INCLUDES "")
set(GSBK_DEFS "")
macro(gsbk_def name)
  list(APPEND GSBK_DEFS "${name}|${ARGN}")
endmacro()
if(GSBK_SERVER STREQUAL "x11")
  find_package(X11 REQUIRED)
  foreach(c Xext Xt Xmu Xft Xrender)
    if(NOT X11_${c}_FOUND)
      message(FATAL_ERROR "gnustep-back (x11, cairo): lib${c} not found.")
    endif()
  endforeach()
  find_package(Freetype REQUIRED)
  find_package(Fontconfig REQUIRED)
  find_path(GSBK_CAIRO_INCLUDE_DIR cairo.h PATH_SUFFIXES cairo)
  find_library(GSBK_CAIRO_LIBRARY cairo)
  if(NOT GSBK_CAIRO_INCLUDE_DIR OR NOT GSBK_CAIRO_LIBRARY)
    message(FATAL_ERROR "gnustep-back: cairo not found (the system's cairo with "
      "cairo-xlib and cairo-ft, e.g. libcairo2-dev), or use GNUSTEP_GUI_BACKEND=headless.")
  endif()
  foreach(h cairo-xlib.h cairo-ft.h)
    if(NOT EXISTS "${GSBK_CAIRO_INCLUDE_DIR}/${h}")
      message(FATAL_ERROR "gnustep-back: ${h} not found in ${GSBK_CAIRO_INCLUDE_DIR}.")
    endif()
  endforeach()
  add_library(gs_cairo UNKNOWN IMPORTED)
  set_target_properties(gs_cairo PROPERTIES IMPORTED_LOCATION "${GSBK_CAIRO_LIBRARY}"
    INTERFACE_INCLUDE_DIRECTORIES "${GSBK_CAIRO_INCLUDE_DIR}")

  # The X11 part: libX11, Xext, Xt, Xmu are required; the extensions are
  # used when found.
  gsbk_def(HAVE_LIBXEXT 1)
  gsbk_def(HAVE_LIBXT 1)
  gsbk_def(HAVE_LIBXMU 1)
  set(GSBK_LIBS X11::X11 X11::Xext X11::Xt X11::Xmu)
  set(CMAKE_REQUIRED_INCLUDES ${X11_INCLUDE_DIR})
  set(CMAKE_REQUIRED_LIBRARIES ${X11_X11_LIB})
  if(X11_Xfixes_FOUND)
    gsbk_def(HAVE_XFIXES 1)
    list(APPEND GSBK_LIBS X11::Xfixes)
  endif()
  if(X11_Xcursor_FOUND)
    gsbk_def(HAVE_XCURSOR 1)
    list(APPEND GSBK_LIBS X11::Xcursor)
  endif()
  check_include_files("X11/Xlib.h;X11/extensions/shape.h" GSBK_HAVE_SHAPE_H)
  if(GSBK_HAVE_SHAPE_H)
    gsbk_def(HAVE_X11_EXTENSIONS_SHAPE_H 1)
    check_library_exists(Xext XShapeCombineMask "${X11_LIBRARY_DIR}" GSBK_HAVE_XSHAPE)
    if(GSBK_HAVE_XSHAPE)
      gsbk_def(HAVE_XSHAPE 1)
    endif()
  endif()
  check_include_files("X11/X.h;X11/Xlib.h;X11/Xutil.h;X11/extensions/sync.h"
    GSBK_HAVE_SYNC_H)
  if(GSBK_HAVE_SYNC_H)
    gsbk_def(HAVE_X11_EXTENSIONS_SYNC_H 1)
  endif()
  check_include_file("X11/extensions/Xrandr.h" GSBK_HAVE_XRANDR_H)
  if(GSBK_HAVE_XRANDR_H AND X11_Xrandr_FOUND)
    gsbk_def(HAVE_X11_EXTENSIONS_XRANDR_H 1)
    gsbk_def(HAVE_XRANDR 1)
    list(APPEND GSBK_LIBS X11::Xrandr)
  endif()
  check_include_files("X11/Xlib.h;X11/extensions/XShm.h" GSBK_HAVE_XSHM_H)
  check_function_exists(shmctl GSBK_HAVE_SHMCTL)
  if(GSBK_HAVE_XSHM_H)
    gsbk_def(HAVE_X11_EXTENSIONS_XSHM_H 1)
  endif()
  if(GSBK_HAVE_SHMCTL)
    gsbk_def(HAVE_SHMCTL 1)
  endif()
  if(GSBK_HAVE_XSHM_H AND GSBK_HAVE_SHMCTL)
    gsbk_def(XSHM 1)
  endif()
  check_function_exists(XInternAtoms GSBK_HAVE_XINTERNATOMS)
  if(GSBK_HAVE_XINTERNATOMS)
    gsbk_def(HAVE_XINTERNATOMS 1)
  endif()
  gsbk_def(USE_XIM 1)

  # Xft and fontconfig ("Extended font support & UTF8 support").
  gsbk_def(HAVE_XFT 1)
  set(CMAKE_REQUIRED_LIBRARIES ${X11_Xft_LIB} ${X11_X11_LIB})
  check_function_exists(XftDrawStringUtf8 GSBK_HAVE_UTF8)
  if(GSBK_HAVE_UTF8)
    gsbk_def(HAVE_UTF8 1)
  endif()
  check_function_exists(Xutf8LookupString GSBK_HAVE_XUTF8LOOKUPSTRING)
  if(GSBK_HAVE_XUTF8LOOKUPSTRING)
    gsbk_def(HAVE_XUTF8LOOKUPSTRING 1)
  endif()
  gsbk_def(HAVE_FC 1)
  # cairo with xlib and XRender.
  gsbk_def(XRENDER 1)
  unset(CMAKE_REQUIRED_INCLUDES)
  unset(CMAKE_REQUIRED_LIBRARIES)
  list(APPEND GSBK_LIBS gs_cairo X11::Xrender X11::Xft Fontconfig::Fontconfig
    Freetype::Freetype)
elseif(GSBK_SERVER STREQUAL "win32")
  # WIN32_LIBS and WGL_LIBS.
  gsbk_def(HAVE_WGL 1)
  set(GSBK_LIBS ${GSG_WIN32_LIBS} msimg32 imm32 opengl32)
endif()
set(CMAKE_REQUIRED_LIBRARIES "")
if(NOT WIN32)
  check_library_exists(m floor "" GSBK_HAVE_LIBM)
  if(GSBK_HAVE_LIBM)
    list(APPEND GSBK_LIBS m)
  endif()
endif()

# --- config.h ----------------------------------------------------------------------
function(gsbk_write_config_h)
  gs_cfg_read_template("${GSBK}/config.h.in")
  foreach(n IN LISTS GS_CFG_NAMES)
    unset(GS_CFG_${n})
  endforeach()
  set(CMAKE_REQUIRED_DEFINITIONS "")
  set(CMAKE_REQUIRED_LIBRARIES "")
  # Only the generic checks of things that do not depend on the window
  # system; those are set above.
  set(names ${GS_CFG_NAMES})
  set(GS_CFG_NAMES "")
  foreach(n IN LISTS names)
    if(n MATCHES "^HAVE_(STD|STRING|INTTYPES|SYS_|UNISTD|SYSLOG|USLEEP)")
      list(APPEND GS_CFG_NAMES ${n})
    endif()
  endforeach()
  gs_cfg_generic_checks()
  set(GS_CFG_NAMES ${names})
  foreach(d IN LISTS GSBK_DEFS)
    string(FIND "${d}" "|" i)
    string(SUBSTRING "${d}" 0 ${i} n)
    math(EXPR i "${i} + 1")
    string(SUBSTRING "${d}" ${i} -1 v)
    gs_cfg_set(${n} "${v}")
  endforeach()
  gs_cfg_set(BUILD_SERVER SERVER_${GSBK_SERVER})
  gs_cfg_set(BUILD_GRAPHICS GRAPHICS_${GSBK_GRAPHICS})
  gs_cfg_set(USE_WRASTER 0)
  gs_cfg_set(STDC_HEADERS 1)
  foreach(p BUGREPORT NAME STRING TARNAME URL VERSION)
    gs_cfg_set(PACKAGE_${p} "\"\"")
  endforeach()
  gs_cfg_write_config_h("${GSBK}/config.h.in" "${GSBK_GEN}/config.h")
endfunction()
gsbk_write_config_h()

# --- File lists ----------------------------------------------------------------------
set(GSMK__NAMES "")
gs_make_set(GNUSTEP_TARGET_OS ${GS_TARGET_OS})
gs_make_set(BUILD_SERVER ${GSBK_SERVER})
gs_make_set(BUILD_GRAPHICS ${GSBK_GRAPHICS})
gs_make_set(WITH_GLITZ no)
gs_make_set(WITH_WRASTER no)
gs_make_set(USE_WRASTER 0)
gs_make_set(WITH_EGL no)
gs_make_set(BACKEND_NAME back)
# Read as for the bundle, whose resources are installed.
gs_make_set(BACKEND_BUNDLE yes)
gs_make_set(INTERFACE_VERSION_NUMBER ${GSBK_INTERFACE_VERSION_NUMBER})
gs_make_read("${GSBK}/Source/GNUmakefile")
set(_n "libgnustep-back-${GSBK_INTERFACE_VERSION_NUMBER}")
gs_make_words(gsbk_languages ${_n}_LANGUAGES)
gs_make_words(gsbk_localized ${_n}_LOCALIZED_RESOURCE_FILES)
if(NOT gsbk_languages OR NOT gsbk_localized)
  message(FATAL_ERROR "gnustep-back: no resources in Source/GNUmakefile")
endif()
# SUBPROJECTS = $(sort gsc $(BUILD_SERVER) $(BUILD_GRAPHICS)); the reader has
# no $(sort).
set(gsbk_subprojects gsc ${GSBK_SERVER} ${GSBK_GRAPHICS})
list(REMOVE_DUPLICATES gsbk_subprojects)
list(SORT gsbk_subprojects)
set(gsbk_src "${GSBK}/Source/GSBackend.m")
foreach(sp IN LISTS gsbk_subprojects)
  gs_make_read("${GSBK}/Source/${sp}/GNUmakefile")
  gs_make_words(o ${sp}_OBJC_FILES)
  gs_make_words(c ${sp}_C_FILES)
  set(files "")
  foreach(f IN LISTS o c)
    get_filename_component(f "${GSBK}/Source/${sp}/${f}" ABSOLUTE)
    list(APPEND files "${f}")
  endforeach()
  if(NOT files)
    message(FATAL_ERROR "gnustep-back: no files in Source/${sp}/GNUmakefile")
  endif()
  # Source/<sp>/GNUmakefile.preamble.
  if(sp MATCHES "^(win32|winlib)$")
    set_property(SOURCE ${files} APPEND PROPERTY COMPILE_DEFINITIONS WINVER=0x0500)
  endif()
  if(sp STREQUAL "winlib")
    set_property(SOURCE ${files} APPEND PROPERTY INCLUDE_DIRECTORIES "${GSBK}/Source")
  endif()
  list(APPEND gsbk_src ${files})
endforeach()

# --- The library or bundle ---------------------------------------------------------
set(GSBK_BUNDLE "libgnustep-back-${GSBK_INTERFACE_VERSION_NUMBER}")
if(GNUSTEP_LINKAGE STREQUAL "SHARED")
  add_library(gnustep-back MODULE ${gsbk_src})
  set_target_properties(gnustep-back PROPERTIES PREFIX "" OUTPUT_NAME "${GSBK_BUNDLE}")
  if(NOT WIN32)
    # gnustep-make names a bundle's object file without a suffix.
    set_target_properties(gnustep-back PROPERTIES SUFFIX "")
  endif()
else()
  add_library(gnustep-back STATIC ${gsbk_src})
  gs_set_output_name(gnustep-back gnustep-back)
endif()
gs_objc_flags(gnustep-back LIBRARY)
if(MINGW AND GNUSTEP_LINKAGE STREQUAL "SHARED")
  set_target_properties(gnustep-back PROPERTIES PREFIX "")
endif()
# BEFORE: back's config.h, not gnustep-gui's.
target_include_directories(gnustep-back BEFORE PRIVATE "${GSBK_GEN}" "${GSBK}/Headers")
target_compile_options(gnustep-back PRIVATE -Wall)
# gnustep-gui, gnustep-base and libobjc2: the bundle links them; a static
# program gets them from clang's driver.
target_link_libraries(gnustep-back PRIVATE gnustep-gui gnustep-base objc)
gs_deps_link(gnustep-back ${GSBK_LIBS})

if(GNUSTEP_LINKAGE STREQUAL "SHARED")
  set(_b "${GS_ARCH_LIBRARY}/Bundles/${GSBK_BUNDLE}.bundle")
  if(NOT WIN32)
    # From the bundle to the libraries in GS_LIBDIR.
    file(RELATIVE_PATH _rp "/${_b}" "/${GS_LIBDIR}")
    set_target_properties(gnustep-back PROPERTIES INSTALL_RPATH "$ORIGIN/${_rp}")
  endif()
  gs_write_if_changed("${GSBK_GEN}/Info-gnustep.plist" "{
  NSExecutable = \"${GSBK_BUNDLE}\";
  NSPrincipalClass = \"GSBackend\";
  GSBundleShortVersionString = \"${GSBK_VERSION}\";
  GSBundleVersion = ${GSBK_VERSION_NUMBER};
}
")
  install(TARGETS gnustep-back LIBRARY DESTINATION "${_b}" RUNTIME DESTINATION "${_b}")
  install(FILES "${GSBK_GEN}/Info-gnustep.plist" DESTINATION "${_b}/Resources")
  foreach(lang IN LISTS gsbk_languages)
    foreach(f IN LISTS gsbk_localized)
      install(FILES "${GSBK}/Source/${lang}.lproj/${f}"
        DESTINATION "${_b}/Resources/${lang}.lproj")
    endforeach()
  endforeach()
else()
  install(TARGETS gnustep-back ARCHIVE DESTINATION "${GS_LIBDIR}")
endif()
if(GNUSTEP_INSTALL_HEADERS)
  install(FILES "${GSBK}/COPYING.LIB" DESTINATION share/GNUstep/licenses/gnustep-back)
endif()

# --- Tools -------------------------------------------------------------------------
# Built with the shared libraries (a static-only build has none), into
# GS_TOOLDIR, which GNUstep.conf names as the system tools directory: gnustep-gui
# starts gpbs, and NSDistributedNotificationCenter gdnc, from there.
if(GNUSTEP_LINKAGE STREQUAL "SHARED")
  file(RELATIVE_PATH _rp "/${GS_TOOLDIR}" "/${GS_LIBDIR}")
  function(gs_tool name)
    cmake_parse_arguments(T "" "" "SOURCES;INCLUDES;LIBS" ${ARGN})
    add_executable(${name} ${T_SOURCES})
    gs_objc_flags(${name} CLIENT)
    # BEFORE: the tool's own config.h comes before gnustep-gui's.
    target_include_directories(${name} BEFORE PRIVATE ${T_INCLUDES})
    target_link_libraries(${name} PRIVATE ${T_LIBS} gnustep-base objc)
    if(NOT WIN32)
      set_target_properties(${name} PROPERTIES INSTALL_RPATH "$ORIGIN/${_rp}")
    endif()
    install(TARGETS ${name} RUNTIME DESTINATION "${GS_TOOLDIR}")
  endfunction()

  # base Tools/GNUmakefile and Makefile.preamble.
  gs_tool(gdnc SOURCES "${GSB}/Tools/gdnc.m"
    INCLUDES "${GSB_GEN}" "${GSB}/Tools" "${GSB}/Source")
  # gui Tools/GNUmakefile.
  gs_tool(make_services SOURCES "${GSG}/Tools/make_services.m")
  # back Tools/GNUmakefile, bundle mode: gpbs has its own copy of the window
  # system code it needs.
  set(_src "${GSBK}/Tools/gpbs.m")
  set(_libs gnustep-gui)
  if(GSBK_SERVER STREQUAL "x11")
    list(APPEND _src "${GSBK}/Tools/xpbs.m" "${GSBK}/Source/x11/xdnd.c")
    list(APPEND _libs ${GSBK_LIBS})
  elseif(GSBK_SERVER STREQUAL "win32")
    list(APPEND _src "${GSBK}/Tools/win32pbs.m")
    list(APPEND _libs ${GSBK_LIBS})
  endif()
  gs_tool(gpbs SOURCES ${_src} INCLUDES "${GSBK_GEN}" "${GSBK}/Headers" LIBS ${_libs})
  # The tools are GPL (gdnc version 2 or later, make_services and gpbs
  # version 3 or later), unlike the libraries.
  install(FILES "${GSB}/COPYING" DESTINATION share/GNUstep/licenses/gnustep-base)
  install(FILES "${GSG}/COPYING" DESTINATION share/GNUstep/licenses/gnustep-gui)
  install(FILES "${GSBK}/COPYING" DESTINATION share/GNUstep/licenses/gnustep-back)
endif()
