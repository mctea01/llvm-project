# The command line tools of gnustep-base.  Which ones, and their sources, come
# from Tools/GNUmakefile.  They link the shared libraries and go to GS_TOOLDIR,
# which GNUstep.conf names as the system tools directory.
#
# Always built, since the library starts them or connects to them:
#   gdnc    NSDistributedNotificationCenter, and with it NSHTTPCookieStorage
#           and NSURLConnection
#   gdomap  NSSocketPortNameServer (upstream: not with MSVC)
# With GNUSTEP_WITH_TOOLS the rest: plmerge, plutil, defaults, autogsdoc,
# make_strings, ...

include(gnustep-client)

set(GSBT "${GSB}/Tools")
set(GSMK__NAMES "")
gs_make_set(GNUSTEP_TARGET_OS ${GS_TARGET_OS})
gs_make_set(OBJC_RUNTIME_LIB ng)
gs_make_set(add no)
gs_make_read("${GSBT}/GNUmakefile")
gs_make_words(gsbt_tools TOOL_NAME)
gs_make_words(gsbt_ctools CTOOL_NAME)
gs_make_words(gsbt_man1 MAN1_PAGES)
gs_make_words(gsbt_man8 MAN8_PAGES)
gs_make_words(gsbt_res autogsdoc_RESOURCE_FILES)
if(NOT "gdnc" IN_LIST gsbt_tools)
  message(FATAL_ERROR "gnustep-base: no gdnc in Tools/GNUmakefile")
endif()
if(NOT GNUSTEP_WITH_TOOLS)
  set(gsbt_tools gdnc)
endif()

foreach(t IN LISTS gsbt_tools)
  gs_make_words(_src ${t}_OBJC_FILES)
  list(TRANSFORM _src PREPEND "${GSBT}/")
  gs_tool(${t} SOURCES ${_src} INCLUDES "${GSB_GEN}" "${GSBT}" "${GSB}/Source")
endforeach()
set_source_files_properties("${GSBT}/AGSHtml.m" PROPERTIES COMPILE_OPTIONS -fobjc-arc)

foreach(t IN LISTS gsbt_ctools)
  gs_make_words(_src ${t}_C_FILES)
  list(TRANSFORM _src PREPEND "${GSBT}/")
  add_executable(${t} ${_src})
  target_include_directories(${t} PRIVATE "${GSB_GEN}" "${GSBT}" "${GSB}/Source")
  # As configure's default: gdomap takes port 538, which needs root.
  if(WIN32)
    target_link_libraries(${t} PRIVATE ws2_32 advapi32 user32 iphlpapi)
  endif()
  install(TARGETS ${t} RUNTIME DESTINATION "${GS_TOOLDIR}")
endforeach()

if(GNUSTEP_INSTALL_HEADERS)
  # The tools are GPL (gdnc and gdomap version 2 or later, the others version
  # 3 or later), unlike the library.
  install(FILES "${GSB}/COPYING" DESTINATION share/GNUstep/licenses/gnustep-base)
endif()
if(NOT GNUSTEP_WITH_TOOLS)
  return()
endif()

set(GSMK__NAMES "")
gs_make_read("${GSBT}/make_strings/GNUmakefile")
gs_make_words(_src make_strings_OBJC_FILES)
list(TRANSFORM _src PREPEND "${GSBT}/make_strings/")
gs_tool(make_strings SOURCES ${_src} INCLUDES "${GSBT}/make_strings" "${GSB_GEN}" "${GSB}/Source")

if(GNUSTEP_INSTALL_HEADERS)
  list(TRANSFORM gsbt_man1 PREPEND "${GSBT}/")
  list(TRANSFORM gsbt_man8 PREPEND "${GSBT}/")
  list(TRANSFORM gsbt_res PREPEND "${GSBT}/")
  set(_l share/GNUstep/Library)
  install(FILES ${gsbt_man1} DESTINATION "${_l}/Documentation/man/man1")
  install(FILES ${gsbt_man8} DESTINATION "${_l}/Documentation/man/man8")
  install(FILES ${gsbt_res} DESTINATION "${_l}/Tools/Resources/autogsdoc")
endif()
