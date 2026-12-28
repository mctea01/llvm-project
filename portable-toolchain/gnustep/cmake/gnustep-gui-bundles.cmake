# The parts of gnustep-gui that it loads at run time, and its small tools:
#   Library/Bundles/TextConverters/RTFConverter.bundle   RTF and RTFD
#   Library/ColorPickers/*.bundle                        NSColorPanel's pickers
#   Library/Bundles/GSPrinting/GSLPR.bundle (GSWIN32)    printing
#   Library/Bundles/libgmodel.bundle                     .gmodel files
#   set_show_service, gopen, gclose, gcloseall
# Built with the shared libraries only: a static program that loaded a bundle
# would get a second copy of the runtime.  Like the backend, the bundles go
# into the library domain of this target and CRT (GS_ARCH_LIBRARY).
#
# Not built: GSCUPS (libcups), GSspell (aspell), sound, speech and movie.

set(GSGB_GEN "${CMAKE_CURRENT_BINARY_DIR}/gnustep-gui-bundles")
file(MAKE_DIRECTORY "${GSGB_GEN}")

# gs_gui_bundle(<name> <directory of its GNUmakefile> <destination>)
function(gs_gui_bundle name dir dest)
  set(GSMK__NAMES "")
  gs_make_set(GNUSTEP_TARGET_OS ${GS_TARGET_OS})
  gs_make_set(GUI_LIB gnu)
  gs_make_read("${GSG}/${dir}/GNUmakefile")
  gs_make_words(_src ${name}_OBJC_FILES)
  gs_make_words(_res ${name}_RESOURCE_FILES)
  gs_make_words(_loc ${name}_LOCALIZED_RESOURCE_FILES)
  gs_make_words(_lang ${name}_LANGUAGES)
  gs_make_words(_class ${name}_PRINCIPAL_CLASS)
  if(NOT _src)
    message(FATAL_ERROR "gnustep-gui: no ${name}_OBJC_FILES in ${dir}/GNUmakefile")
  endif()
  list(TRANSFORM _src PREPEND "${GSG}/${dir}/")
  list(TRANSFORM _res PREPEND "${GSG}/${dir}/")

  set(_t "gui-${name}")
  add_library(${_t} MODULE ${_src})
  gs_objc_flags(${_t} LIBRARY)
  set_target_properties(${_t} PROPERTIES PREFIX "" OUTPUT_NAME "${name}")
  target_include_directories(${_t} PRIVATE "${GSG}/Source")
  target_link_libraries(${_t} PRIVATE gnustep-gui gnustep-base objc)
  set(_b "${GS_ARCH_LIBRARY}/${dest}/${name}.bundle")
  if(WIN32)
    # As gnustep-make links for Windows; the printing bundle uses GDI and
    # the spooler.
    target_link_libraries(${_t} PRIVATE ${GSG_WIN32_LIBS} winspool)
  else()
    # gnustep-make names a bundle's object file without a suffix.
    file(RELATIVE_PATH _rp "/${_b}" "/${GS_LIBDIR}")
    set_target_properties(${_t} PROPERTIES SUFFIX "" INSTALL_RPATH "$ORIGIN/${_rp}")
  endif()

  set(_info "{\n  NSExecutable = \"${name}\";\n")
  if(_class)
    string(APPEND _info "  NSPrincipalClass = \"${_class}\";\n")
  endif()
  string(APPEND _info "  GSBundleShortVersionString = \"${GSG_VERSION}\";\n"
    "  GSBundleVersion = ${GSG_VERSION_NUMBER};\n}\n")
  file(MAKE_DIRECTORY "${GSGB_GEN}/${name}")
  gs_write_if_changed("${GSGB_GEN}/${name}/Info-gnustep.plist" "${_info}")

  install(TARGETS ${_t} LIBRARY DESTINATION "${_b}" RUNTIME DESTINATION "${_b}")
  install(FILES "${GSGB_GEN}/${name}/Info-gnustep.plist" ${_res}
    DESTINATION "${_b}/Resources")
  foreach(lang IN LISTS _lang)
    foreach(f IN LISTS _loc)
      if(EXISTS "${GSG}/${dir}/${lang}.lproj/${f}")
        install(FILES "${GSG}/${dir}/${lang}.lproj/${f}"
          DESTINATION "${_b}/Resources/${lang}.lproj")
      endif()
    endforeach()
  endforeach()
endfunction()

gs_gui_bundle(RTFConverter TextConverters/RTF Bundles/TextConverters)
foreach(b StandardPicker NamedPicker WheelPicker)
  gs_gui_bundle(${b} ColorPickers ColorPickers)
endforeach()
if(WIN32)
  gs_gui_bundle(GSWIN32 Printing/GSWIN32 Bundles/GSPrinting)
else()
  gs_gui_bundle(GSLPR Printing/GSLPR Bundles/GSPrinting)
endif()
gs_gui_bundle(libgmodel Model Bundles)
if(GS_MSVC)
  # The headers mark libgmodel's classes as gnustep-gui's (dllimport outside
  # gnustep-gui), which clang refuses to define here.  The bundle is built
  # with copies that say dllexport; nothing links it, so the installed headers
  # stay upstream's.
  file(MAKE_DIRECTORY "${GSGB_GEN}/libgmodel/include/GNUstepGUI")
  foreach(h GMArchiver.h IMCustomObject.h IMLoading.h)
    file(READ "${GSG}/Headers/Additions/GNUstepGUI/${h}" _src)
    if(NOT _src MATCHES "\nAPPKIT_EXPORT_CLASS\r?\n@interface")
      message(FATAL_ERROR "${h}: APPKIT_EXPORT_CLASS not found")
    endif()
    string(REGEX REPLACE "\nAPPKIT_EXPORT_CLASS(\r?\n@interface)"
      "\n__declspec(dllexport)\\1" _src "${_src}")
    gs_write_if_changed("${GSGB_GEN}/libgmodel/include/GNUstepGUI/${h}"
      "#line 1 \"${GSG}/Headers/Additions/GNUstepGUI/${h}\"\n${_src}")
  endforeach()
  target_include_directories(gui-libgmodel BEFORE PRIVATE
    "${GSGB_GEN}/libgmodel/include")
endif()

foreach(t set_show_service gopen gclose gcloseall)
  gs_tool(${t} SOURCES "${GSG}/Tools/${t}.m" LIBS gnustep-gui)
endforeach()
