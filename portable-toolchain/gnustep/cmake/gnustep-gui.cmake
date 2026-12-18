# gnustep-gui (AppKit) built without configure or gnustep-make.
#
# The file lists come from upstream's Source/GNUmakefile, config.h from the
# checks in configure.ac.  libtiff (required), libpng and zlib come from
# build-gnustep.cmake; jpeg, gif, ImageMagick, aspell, CUPS, sound, speech and
# NSMovie are not built, as with configure when they are not found.
#
# The backend (gnustep-back.cmake): a shared gnustep-gui loads it as a bundle
# at run time (upstream's default, BACKEND_BUNDLE); a static gnustep-gui calls
# GSBackend directly (upstream's library mode), and clang's driver links the
# static gnustep-back after it.
set(GSG "${GNUSTEP_GUI_SOURCE_DIR}")
if(NOT GSG OR NOT EXISTS "${GSG}/Source/NSApplication.m")
  message(FATAL_ERROR "gnustep-gui sources not found in '${GSG}' "
    "(GNUSTEP_GUI_SOURCE_DIR).")
endif()
set(GSG_GEN "${CMAKE_CURRENT_BINARY_DIR}/gnustep-gui")
file(MAKE_DIRECTORY "${GSG_GEN}/GNUstepGUI")

# --- Version and file lists ---------------------------------------------------
file(STRINGS "${GSG}/Version" _ver REGEX "^[A-Z_]+=[0-9]")
foreach(l IN LISTS _ver)
  if(l MATCHES "^([A-Z_]+)=(.*)$")
    set("GSG_${CMAKE_MATCH_1}" "${CMAKE_MATCH_2}")
  endif()
endforeach()
set(GSG_VERSION
  "${GSG_GNUSTEP_GUI_MAJOR_VERSION}.${GSG_GNUSTEP_GUI_MINOR_VERSION}.${GSG_GNUSTEP_GUI_SUBMINOR_VERSION}")
set(GSG_INTERFACE "${GSG_GNUSTEP_GUI_MAJOR_VERSION}.${GSG_GNUSTEP_GUI_MINOR_VERSION}")
set(GSG_RESOURCES
  "share/GNUstep/Library/Libraries/gnustep-gui/Versions/${GSG_INTERFACE}/Resources")

set(GSMK__NAMES "")
gs_make_set(GNUSTEP_TARGET_OS ${GS_TARGET_OS})
gs_make_set(FOUNDATION_LIB gnu)
gs_make_set(BUILD_MOVIE no)
gs_make_read("${GSG}/Source/GNUmakefile")
gs_make_words(gsg_objc libgnustep-gui_OBJC_FILES)
gs_make_words(gsg_c libgnustep-gui_C_FILES)
gs_make_words(gsg_appkit_headers APPKIT_HEADERS)
gs_make_words(gsg_gui_headers GUI_HEADERS)
gs_make_words(gsg_cocoa_headers COCOA_HEADERS)
if(NOT gsg_objc OR NOT gsg_appkit_headers OR NOT gsg_gui_headers)
  message(FATAL_ERROR "gnustep-gui: no file lists in Source/GNUmakefile")
endif()
# Per-file flags (<file>_FILE_FLAGS).
foreach(f IN LISTS gsg_objc gsg_c)
  if(DEFINED GSMK_${f}_FILE_FLAGS)
    separate_arguments(_fl UNIX_COMMAND "${GSMK_${f}_FILE_FLAGS}")
    set_property(SOURCE "${GSG}/Source/${f}" APPEND PROPERTY COMPILE_OPTIONS ${_fl})
  endif()
endforeach()
list(TRANSFORM gsg_objc PREPEND "${GSG}/Source/")
list(TRANSFORM gsg_c PREPEND "${GSG}/Source/")

# gui-0_33_0 does not compile with the Windows SDK's headers, which upstream
# master fixed: NSDataLinkManager.m includes <unistd.h> without checking
# HAVE_UNISTD_H, and NSDatePickerCell.m uses M_PI, which UCRT's <math.h>
# defines only with _USE_MATH_DEFINES.  MSVC targets build copies with
# master's fixes; #line keeps the original names and line numbers.
if(GS_MSVC)
  file(MAKE_DIRECTORY "${GSG_GEN}/Source")
  set(_file NSDataLinkManager.m)
  file(READ "${GSG}/Source/${_file}" _src)
  if(NOT _src MATCHES "\n#import <unistd\\.h>\r?\n")
    message(FATAL_ERROR "${_file}: #import <unistd.h> not found")
  endif()
  # HAVE_UNISTD_H is never defined for MSVC targets.
  string(REGEX REPLACE "\n#import <unistd\\.h>(\r?\n)"
    "\n/* #import <unistd.h>: only with HAVE_UNISTD_H */\\1" _src "${_src}")
  gs_write_if_changed("${GSG_GEN}/Source/${_file}"
    "#line 1 \"${GSG}/Source/${_file}\"\n${_src}")
  set(_file NSDatePickerCell.m)
  file(READ "${GSG}/Source/${_file}" _src)
  gs_write_if_changed("${GSG_GEN}/Source/${_file}"
    "#ifndef M_PI\n#define M_PI 3.1415926535897932384626434\n#endif\n#line 1 \"${GSG}/Source/${_file}\"\n${_src}")
  foreach(_file NSDataLinkManager.m NSDatePickerCell.m)
    list(REMOVE_ITEM gsg_objc "${GSG}/Source/${_file}")
    list(APPEND gsg_objc "${GSG_GEN}/Source/${_file}")
    # The copies include headers from upstream's Source directory.
    set_property(SOURCE "${GSG_GEN}/Source/${_file}" APPEND PROPERTY
      INCLUDE_DIRECTORIES "${GSG}/Source")
  endforeach()
endif()

# GSFontAssetDownloader.h marks its class with gnustep-base's GS_EXPORT_CLASS,
# which outside gnustep-base is dllimport, so on Windows the class is not
# exported from gnustep-gui (and an assertion-enabled clang aborts on the
# dllimport definition).  Upstream master still has it; every other gui header
# uses APPKIT_EXPORT_CLASS.  The copy in ${GSG_GEN}, which comes first on the
# include path, uses that, and is installed in place of the original.  On ELF
# both macros are empty.
set(_file GSFontAssetDownloader.h)
file(READ "${GSG}/Headers/Additions/GNUstepGUI/${_file}" _src)
if(NOT _src MATCHES "\nGS_EXPORT_CLASS\r?\n@interface GSFontAssetDownloader ")
  message(FATAL_ERROR "${_file}: GS_EXPORT_CLASS not found")
endif()
string(REGEX REPLACE "\nGS_EXPORT_CLASS(\r?\n@interface GSFontAssetDownloader )"
  "\nAPPKIT_EXPORT_CLASS\\1" _src "${_src}")
# No #line: the copy is installed, and would name the build directory.
gs_write_if_changed("${GSG_GEN}/GNUstepGUI/${_file}" "${_src}")

# Resources: the top GNUmakefile's resource subprojects.
set(GSMK__NAMES "")
gs_make_read("${GSG}/Images/GNUmakefile")
gs_make_words(gsg_images Images_RESOURCE_FILES)
gs_make_read("${GSG}/Sounds/GNUmakefile")
gs_make_words(gsg_sounds Sounds_RESOURCE_FILES)
gs_make_read("${GSG}/Resources/GNUmakefile")
gs_make_words(gsg_res_languages gui-resources_LANGUAGES)
gs_make_words(gsg_res_localized gui-resources_LOCALIZED_RESOURCE_FILES)
gs_make_words(gsg_res_files gui-resources_RESOURCE_FILES)
gs_make_read("${GSG}/Panels/GNUmakefile")
gs_make_words(gsg_panel_languages LANGUAGES)
gs_make_words(gsg_panels LOCALIZED_RESOURCE_COMPONENTS)
gs_make_read("${GSG}/PrinterTypes/GNUmakefile")
gs_make_words(gsg_ppd_dirs RESOURCE_DIRS)
gs_make_words(gsg_ps_files RESOURCE_FILES)

# --- config.h -------------------------------------------------------------------
# In a function, so the GS_CFG_* values of gnustep-base's config.h stay as
# they are.
function(gsg_write_config_h)
  gs_cfg_read_template("${GSG}/Headers/Additions/GNUstepGUI/config.h.in")
  foreach(n IN LISTS GS_CFG_NAMES)
    unset(GS_CFG_${n})
  endforeach()
  set(CMAKE_REQUIRED_DEFINITIONS "")
  set(CMAKE_REQUIRED_LIBRARIES "")
  # AC_CHECK_LIB(m, main) comes first, so the function checks see libm.
  if(NOT WIN32)
    check_library_exists(m floor "" GSG_HAVE_LIBM)
    if(GSG_HAVE_LIBM)
      gs_cfg_set(HAVE_LIBM 1)
      set(CMAKE_REQUIRED_LIBRARIES m)
    endif()
  endif()
  gs_cfg_generic_checks()

  # AC_FUNC_GETMNTENT and the mntent members (configure.ac).
  if(GS_CFG_HAVE_MNTENT_H)
    check_symbol_exists(getmntent "stdio.h;mntent.h" GSG_HAVE_GETMNTENT)
    if(GSG_HAVE_GETMNTENT)
      gs_cfg_set(HAVE_GETMNTENT 1)
    endif()
    check_struct_has_member("struct mntent" mnt_fsname mntent.h GSG_MNT_FSNAME)
    if(GSG_MNT_FSNAME)
      gs_cfg_set(MNT_FSNAME mnt_fsname)
    endif()
    check_struct_has_member("struct mntent" mnt_dir mntent.h GSG_MNT_DIR)
    if(GSG_MNT_DIR)
      gs_cfg_set(MNT_MEMB mnt_dir)
    endif()
  endif()
  # AC_CHECK_MEMBERS with the includes configure uses.
  set(inc "")
  foreach(h sys/statvfs.h sys/vfs.h)
    string(MAKE_C_IDENTIFIER "HAVE_${h}" v)
    string(TOUPPER "${v}" v)
    if(GS_CFG_${v})
      list(APPEND inc "${h}")
    endif()
  endforeach()
  if(inc)
    foreach(p "STATFS_F_FLAGS|statfs|f_flags" "STATFS_F_OWNER|statfs|f_owner")
      string(REPLACE "|" ";" p "${p}")
      list(GET p 0 n)
      list(GET p 1 s)
      list(GET p 2 m)
      check_struct_has_member("struct ${s}" ${m} "${inc}" GSG_CHK_${n})
      if(GSG_CHK_${n})
        gs_cfg_set(HAVE_STRUCT_${n} 1)
      endif()
    endforeach()
  endif()
  if(GS_CFG_HAVE_SYS_STATVFS_H)
    foreach(p "STATVFS_F_FLAG|f_flag" "STATVFS_F_OWNER|f_owner")
      string(REPLACE "|" ";" p "${p}")
      list(GET p 0 n)
      list(GET p 1 m)
      check_struct_has_member("struct statvfs" ${m} sys/statvfs.h GSG_CHK_${n})
      if(GSG_CHK_${n})
        gs_cfg_set(HAVE_STRUCT_${n} 1)
      endif()
    endforeach()
  endif()

  gs_cfg_set(STDC_HEADERS 1)
  foreach(p BUGREPORT NAME STRING TARNAME URL VERSION)
    gs_cfg_set(PACKAGE_${p} "\"\"")
  endforeach()
  # The libraries build-gnustep.cmake builds.
  gs_cfg_set(HAVE_LIBTIFF 1)
  gs_cfg_set(HAVE_LIBPNG 1)
  gs_cfg_set(HAVE_PNG_H 1)
  gs_cfg_set(HAVE_LIBZ 1)
  # ICU (GSCharacterPanel): the unicode/ headers, which Windows' icu.dll does
  # not have, so only elsewhere.
  set(GSG_ICU_LIBS "")
  if(GS_HAVE_ICU AND NOT WIN32)
    set(all TRUE)
    foreach(h ubrk ucal uchar ucnv ucol ucurr udat udatpg uloc ulocdata
              unorm2 unum uregex usearch ustring utext utypes)
      string(TOUPPER "${h}" H)
      check_include_file("unicode/${h}.h" GS_CHK_ICU_${H})
      if(GS_CHK_ICU_${H})
        gs_cfg_set(HAVE_UNICODE_${H}_H 1)
      else()
        set(all FALSE)
      endif()
    endforeach()
    if(all)
      set(GSG_ICU_LIBS ${GSB_ICU_LIBS})
    endif()
  endif()
  set(GSG_ICU_LIBS "${GSG_ICU_LIBS}" PARENT_SCOPE)
  set(GSG_HAVE_LIBM "${GSG_HAVE_LIBM}" PARENT_SCOPE)
  gs_cfg_write_config_h("${GSG}/Headers/Additions/GNUstepGUI/config.h.in"
    "${GSG_GEN}/config.h")
endfunction()
gsg_write_config_h()

# GSVersion.h (configure substitutes the Version values).
file(READ "${GSG}/Headers/Additions/GNUstepGUI/GSVersion.h.in" _t)
string(REPLACE "@GNUSTEP_GUI_VERSION@" "${GSG_VERSION}" _t "${_t}")
foreach(k MAJOR MINOR SUBMINOR)
  string(REPLACE "@GNUSTEP_GUI_${k}_VERSION@" "${GSG_GNUSTEP_GUI_${k}_VERSION}"
    _t "${_t}")
endforeach()
if(_t MATCHES "@[A-Z_]+@")
  message(FATAL_ERROR "gnustep-gui: GSVersion.h.in has an unknown substitution "
    "(${CMAKE_MATCH_0}).")
endif()
gs_write_if_changed("${GSG_GEN}/GNUstepGUI/GSVersion.h" "${_t}")

# Info-gnustep.plist (Source/GNUmakefile.postamble).
gs_write_if_changed("${GSG_GEN}/Info-gnustep.plist" "{
  NSExecutable = \"gnustep-gui\";
  NSPrincipalClass = \"NSApplication\";
  GSBundleShortVersionString = \"${GSG_VERSION}\";
  GSBundleVersion = ${GSG_VERSION_NUMBER};
  CFBundleShortVersionString = \"${GSG_VERSION}\";
  CFBundleVersion = ${GSG_VERSION_NUMBER};
}
")

# --- Flags shared with gnustep-back and the tools -------------------------------
# gnustep-make's flags for the ng-gnu-gnu combo.  <kind> is LIBRARY for
# gnustep-gui and gnustep-back, CLIENT for code that uses the libraries.
function(gs_objc_flags target kind)
  target_compile_definitions(${target} PRIVATE
    GNUSTEP GNUSTEP_BASE_LIBRARY=1 GNU_GUI_LIBRARY=1 GNUSTEP_RUNTIME=1
    _NONFRAGILE_ABI=1 _NATIVE_OBJC_EXCEPTIONS)
  if(GNUSTEP_LINKAGE STREQUAL "SHARED")
    if(WIN32)
      target_compile_definitions(${target} PRIVATE GNUSTEP_WITH_DLL)
    endif()
  else()
    target_compile_definitions(${target} PRIVATE OBJC_STATIC)
  endif()
  target_compile_options(${target} PRIVATE
    -fno-strict-aliasing -fexceptions -fblocks
    "$<$<COMPILE_LANGUAGE:OBJC,OBJCXX>:-fobjc-exceptions>"
    -fobjc-runtime=gnustep-2.2 -fconstant-string-class=NSConstantString
    -Wno-import)
  if(GNUSTEP_LINKAGE STREQUAL "STATIC" AND WIN32)
    target_compile_options(${target} PRIVATE -static-libclosure)
  endif()
  if(NOT WIN32)
    target_compile_options(${target} PRIVATE -pthread)
  endif()
  target_include_directories(${target} PRIVATE
    "${GSG_GEN}" "${GSG}/Headers/Additions" "${GSG}/Headers"
    "${GSB_GEN}" "${GSB}/Headers" "${OBJC2_INCLUDE_DIR}")
  # Foundation/NSOperation.h includes dispatch/dispatch.h when gnustep-base
  # uses libdispatch.
  if(GNUSTEP_WITH_LIBDISPATCH)
    target_include_directories(${target} PRIVATE
      "$<TARGET_PROPERTY:gs::dispatch,INTERFACE_INCLUDE_DIRECTORIES>")
    target_compile_definitions(${target} PRIVATE
      "$<TARGET_PROPERTY:gs::dispatch,INTERFACE_COMPILE_DEFINITIONS>")
  endif()
  if(GNUSTEP_LINKAGE STREQUAL "SHARED" AND WIN32)
    set_target_properties(${target} PROPERTIES LINKER_LANGUAGE CXX)
  else()
    # CMake has no OBJC rules for ELF sonames and run paths (no
    # Platform/Linux-Clang-OBJC), so link with the C rules, as gnustep-base
    # does through its C files.
    set_target_properties(${target} PROPERTIES LINKER_LANGUAGE C)
  endif()
  if(MINGW AND kind STREQUAL "LIBRARY")
    set_target_properties(${target} PROPERTIES PREFIX "lib")
    if(GNUSTEP_LINKAGE STREQUAL "SHARED")
      # As gnustep-make links MinGW DLLs and bundles (see gnustep-base.cmake).
      target_link_options(${target} PRIVATE "LINKER:--export-all-symbols")
    endif()
  endif()
endfunction()

# Windows libraries (gnustep-make's TARGET_SYSTEM_LIBS for mingw32/windows).
if(WIN32)
  set(GSG_WIN32_LIBS ws2_32 advapi32 comctl32 user32 comdlg32 mpr netapi32
    kernel32 shell32 gdi32)
endif()

# --- The library ------------------------------------------------------------------
add_library(gnustep-gui ${GNUSTEP_LINKAGE} ${gsg_objc} ${gsg_c})
gs_set_output_name(gnustep-gui gnustep-gui)
gs_objc_flags(gnustep-gui LIBRARY)
target_include_directories(gnustep-gui PRIVATE "${GSG}/Source")
# Source/GNUmakefile.preamble.
target_compile_definitions(gnustep-gui PRIVATE
  "GNUSTEP_TARGET_DIR=\".\""
  "GNUSTEP_TARGET_CPU=\"${GS_TARGET_CPU}\""
  "GNUSTEP_TARGET_OS=\"${GS_TARGET_OS}\""
  "LIBRARY_COMBO=\"ng-gnu-gnu\""
  "GNUSTEP_BASE_HAVE_LIBXML=$<BOOL:${GNUSTEP_WITH_LIBXML2}>")
target_compile_options(gnustep-gui PRIVATE -Wall)
if(GNUSTEP_LINKAGE STREQUAL "SHARED")
  target_compile_definitions(gnustep-gui PRIVATE BACKEND_BUNDLE=1)
  if(WIN32)
    target_compile_definitions(gnustep-gui PRIVATE BUILD_libgnustep_gui_DLL=1)
  endif()
endif()
target_link_libraries(gnustep-gui PRIVATE gnustep-base objc)
set(GSG_SYSTEM_LIBS ${GSG_ICU_LIBS} ${GSG_WIN32_LIBS})
if(GSG_HAVE_LIBM)
  list(APPEND GSG_SYSTEM_LIBS m)
endif()
if(NOT WIN32)
  list(APPEND GSG_SYSTEM_LIBS Threads::Threads)
endif()
if(GS_DEPS_STATIC)
  set(GSG_PNG PNG::png_static)
else()
  set(GSG_PNG PNG::png_shared)
endif()
gs_deps_link(gnustep-gui TIFF::tiff ${GSG_PNG} ZLIB::ZLIB ${GSG_SYSTEM_LIBS})
if(GNUSTEP_LINKAGE STREQUAL "SHARED")
  gs_deps_rpath(gnustep-gui)
  set_target_properties(gnustep-gui PROPERTIES
    VERSION ${GSG_VERSION} SOVERSION ${GSG_INTERFACE})
endif()

install(TARGETS gnustep-gui
  RUNTIME DESTINATION "${GS_BINDIR}"
  LIBRARY DESTINATION "${GS_LIBDIR}"
  ARCHIVE DESTINATION "${GS_LIBDIR}")

if(GNUSTEP_INSTALL_HEADERS)
  list(TRANSFORM gsg_appkit_headers PREPEND "${GSG}/Headers/AppKit/")
  list(TRANSFORM gsg_cocoa_headers PREPEND "${GSG}/Headers/Cocoa/")
  list(REMOVE_ITEM gsg_gui_headers GSVersion.h GSFontAssetDownloader.h)
  list(TRANSFORM gsg_gui_headers PREPEND "${GSG}/Headers/Additions/GNUstepGUI/")
  install(FILES ${gsg_appkit_headers} DESTINATION include/AppKit)
  install(FILES ${gsg_cocoa_headers} DESTINATION include/Cocoa)
  install(FILES ${gsg_gui_headers} "${GSG_GEN}/GNUstepGUI/GSVersion.h"
    "${GSG_GEN}/GNUstepGUI/GSFontAssetDownloader.h"
    DESTINATION include/GNUstepGUI)

  # Resources, where the GNUmakefiles put them.
  set(_lib share/GNUstep/Library)
  install(FILES "${GSG_GEN}/Info-gnustep.plist" DESTINATION "${GSG_RESOURCES}")
  list(TRANSFORM gsg_images PREPEND "${GSG}/Images/")
  install(FILES ${gsg_images} DESTINATION ${_lib}/Images)
  list(TRANSFORM gsg_sounds PREPEND "${GSG}/Sounds/")
  install(FILES ${gsg_sounds} DESTINATION ${_lib}/Sounds)
  install(FILES "${GSG}/KeyBindings/DefaultKeyBindings.dict"
    DESTINATION ${_lib}/KeyBindings)
  foreach(f IN LISTS gsg_res_files)
    get_filename_component(d "${f}" DIRECTORY)
    install(FILES "${GSG}/Resources/${f}" DESTINATION "${GSG_RESOURCES}/${d}")
  endforeach()
  foreach(lang IN LISTS gsg_res_languages)
    foreach(f IN LISTS gsg_res_localized)
      install(FILES "${GSG}/Resources/${lang}.lproj/${f}"
        DESTINATION "${GSG_RESOURCES}/${lang}.lproj")
    endforeach()
  endforeach()
  foreach(lang IN LISTS gsg_panel_languages)
    foreach(p IN LISTS gsg_panels)
      if(IS_DIRECTORY "${GSG}/Panels/${lang}.lproj/${p}")
        install(DIRECTORY "${GSG}/Panels/${lang}.lproj/${p}"
          DESTINATION "${GSG_RESOURCES}/${lang}.lproj")
      endif()
    endforeach()
  endforeach()
  list(TRANSFORM gsg_ps_files PREPEND "${GSG}/PrinterTypes/")
  install(FILES ${gsg_ps_files} DESTINATION ${_lib}/PostScript)
  foreach(d IN LISTS gsg_ppd_dirs)
    file(GLOB _ppd "${GSG}/PrinterTypes/${d}/*.ppd")
    install(FILES ${_ppd} DESTINATION ${_lib}/PostScript/PPD/${d})
  endforeach()
  install(FILES "${GSG}/COPYING.LIB" DESTINATION share/GNUstep/licenses/gnustep-gui)
endif()
