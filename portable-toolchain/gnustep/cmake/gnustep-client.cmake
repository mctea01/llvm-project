# Flags and rules for what is built on the gnustep-base of this build:
# gnustep-gui, gnustep-back and the tools.
include_guard()

# gnustep-make's flags for the ng-gnu-gnu combo.  <kind> is LIBRARY for
# gnustep-gui and gnustep-back, CLIENT for code that uses the libraries.
function(gs_objc_flags target kind)
  target_compile_definitions(${target} PRIVATE
    GNUSTEP GNUSTEP_BASE_LIBRARY=1 GNUSTEP_RUNTIME=1
    _NONFRAGILE_ABI=1 _NATIVE_OBJC_EXCEPTIONS)
  if(GNUSTEP_WITH_GUI)
    target_compile_definitions(${target} PRIVATE GNU_GUI_LIBRARY=1)
    target_include_directories(${target} PRIVATE
      "${GSG_GEN}" "${GSG}/Headers/Additions" "${GSG}/Headers")
  endif()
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

# A tool that links the shared libraries, installed into GS_TOOLDIR.
function(gs_tool name)
  cmake_parse_arguments(T "" "" "SOURCES;INCLUDES;LIBS" ${ARGN})
  add_executable(${name} ${T_SOURCES})
  gs_objc_flags(${name} CLIENT)
  # BEFORE: the tool's own config.h comes before gnustep-gui's.
  target_include_directories(${name} BEFORE PRIVATE ${T_INCLUDES})
  target_link_libraries(${name} PRIVATE ${T_LIBS} gnustep-base objc)
  if(NOT WIN32)
    file(RELATIVE_PATH _rp "/${GS_TOOLDIR}" "/${GS_LIBDIR}")
    set_target_properties(${name} PROPERTIES INSTALL_RPATH "$ORIGIN/${_rp}")
  endif()
  install(TARGETS ${name} RUNTIME DESTINATION "${GS_TOOLDIR}")
endfunction()
