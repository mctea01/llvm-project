# The command line tools of gnustep-base.  Which ones, and their sources, come
# from Tools/GNUmakefile.  They link the shared libraries and go to GS_TOOLDIR,
# which GNUstep.conf names as the system tools directory.
#
# Always built, since the library starts them or connects to them:
#   gdnc    NSDistributedNotificationCenter, and with it NSHTTPCookieStorage
#           and NSURLConnection
#   gdomap  NSSocketPortNameServer (upstream: not with MSVC)

include(gnustep-client)

set(GSBT "${GSB}/Tools")
set(GSMK__NAMES "")
gs_make_set(GNUSTEP_TARGET_OS ${GS_TARGET_OS})
gs_make_set(OBJC_RUNTIME_LIB ng)
gs_make_set(add no)
gs_make_read("${GSBT}/GNUmakefile")
gs_make_words(gsbt_tools TOOL_NAME)
gs_make_words(gsbt_ctools CTOOL_NAME)
if(NOT "gdnc" IN_LIST gsbt_tools)
  message(FATAL_ERROR "gnustep-base: no gdnc in Tools/GNUmakefile")
endif()
set(gsbt_tools gdnc)

foreach(t IN LISTS gsbt_tools)
  gs_make_words(_src ${t}_OBJC_FILES)
  list(TRANSFORM _src PREPEND "${GSBT}/")
  gs_tool(${t} SOURCES ${_src} INCLUDES "${GSB_GEN}" "${GSBT}" "${GSB}/Source")
endforeach()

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
