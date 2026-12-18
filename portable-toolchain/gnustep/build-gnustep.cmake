# Builds the GNUstep sysroot (libffi, libobjc2, gnustep-base) into
# <PREFIX>/sysroot/gnustep with CMake and Ninja only (no bash, autotools or
# gnustep-make).
#
#   cmake -DPREFIX=D:/Toolchain -P build-gnustep.cmake
#   cmake -DPREFIX=D:/Toolchain -DTARGETS="x86_64-pc-windows-msvc;i686-pc-windows-msvc" -P build-gnustep.cmake
#
# Options (-D):
#   PREFIX        toolchain install prefix (required)
#   TARGETS       target triples (default x86_64-pc-windows-msvc)
#   LINKAGES      SHARED and/or STATIC (default both)
#   CRTS          MSVC targets: DLL (/MD) and/or STATIC (/MT) (default both)
#   WORK_DIR      sources and build trees (default ./gnustep-work)
#   CLANG, CLANGXX  compilers (default <PREFIX>/bin/clang and clang++)
#   GIT, NINJA    programs (default git, ninja from PATH)
#   ICU           ON/OFF: use ICU (default: on for Windows targets, off elsewhere)
#   FETCH_ONLY    ON: only fetch and verify the sources
#
# Every source is a pinned commit; the script stops if a checkout differs.
cmake_minimum_required(VERSION 3.20)

# name, repository, tag, commit
set(GS_SOURCES
  "libffi|https://github.com/libffi/libffi.git|v3.5.2|e2eda0cf72a0598b44278cc91860ea402273fa29"
  "libobjc2|https://github.com/gnustep/libobjc2.git|v2.3|e877e782fb965c4e870d2ecf6aff58dddc6290ae"
  "robin-map|https://github.com/Tessil/robin-map.git|v1.4.1|bd14e6830a1474fed9d2d03f5c3b0683d818d540"
  "libs-base|https://github.com/gnustep/libs-base.git|base-1_32_0|15dd3752e86c84bbc10665d64a8b3a8fb0367cf1")

if(NOT PREFIX AND NOT FETCH_ONLY)
  message(FATAL_ERROR "Pass -DPREFIX=<toolchain prefix>.")
endif()
if(NOT TARGETS)
  set(TARGETS x86_64-pc-windows-msvc)
endif()
if(NOT LINKAGES)
  set(LINKAGES SHARED STATIC)
endif()
if(NOT CRTS)
  set(CRTS DLL STATIC)
endif()
if(NOT WORK_DIR)
  set(WORK_DIR "${CMAKE_CURRENT_BINARY_DIR}/gnustep-work")
endif()
if(NOT GIT)
  set(GIT git)
endif()
if(NOT NINJA)
  set(NINJA ninja)
endif()
set(EXE "")
if(CMAKE_HOST_WIN32)
  set(EXE ".exe")
endif()
if(NOT CLANG)
  set(CLANG "${PREFIX}/bin/clang${EXE}")
endif()
if(NOT CLANGXX)
  get_filename_component(CLANG_DIR "${CLANG}" DIRECTORY)
  set(CLANGXX "${CLANG_DIR}/clang++${EXE}")
endif()
file(TO_CMAKE_PATH "${WORK_DIR}" WORK_DIR)
set(icu_arg "")
if(DEFINED ICU)
  set(icu_arg "-DGNUSTEP_ICU=${ICU}")
endif()
file(TO_CMAKE_PATH "${PREFIX}" PREFIX)

function(gs_run)
  cmake_parse_arguments(R "" "WORKING_DIRECTORY;OUTPUT_VARIABLE" "COMMAND" ${ARGN})
  if(NOT R_WORKING_DIRECTORY)
    set(R_WORKING_DIRECTORY "${WORK_DIR}")
  endif()
  if(R_OUTPUT_VARIABLE)
    execute_process(COMMAND ${R_COMMAND} WORKING_DIRECTORY "${R_WORKING_DIRECTORY}"
      RESULT_VARIABLE rc OUTPUT_VARIABLE out OUTPUT_STRIP_TRAILING_WHITESPACE)
    set(${R_OUTPUT_VARIABLE} "${out}" PARENT_SCOPE)
  else()
    execute_process(COMMAND ${R_COMMAND} WORKING_DIRECTORY "${R_WORKING_DIRECTORY}"
      RESULT_VARIABLE rc)
  endif()
  if(NOT rc EQUAL 0)
    string(REPLACE ";" " " cmd "${R_COMMAND}")
    message(FATAL_ERROR "Command failed (${rc}): ${cmd}")
  endif()
endfunction()

# Fetches one pinned commit (shallow) and checks that the tree is that commit
# with no local changes.
function(gs_fetch name url tag commit)
  set(dir "${WORK_DIR}/src/${name}")
  if(NOT EXISTS "${dir}/.git")
    file(MAKE_DIRECTORY "${dir}")
    gs_run(COMMAND ${GIT} init -q WORKING_DIRECTORY "${dir}")
    gs_run(COMMAND ${GIT} config core.autocrlf false WORKING_DIRECTORY "${dir}")
    gs_run(COMMAND ${GIT} remote add origin "${url}" WORKING_DIRECTORY "${dir}")
  endif()
  execute_process(COMMAND ${GIT} rev-parse HEAD WORKING_DIRECTORY "${dir}"
    OUTPUT_VARIABLE head OUTPUT_STRIP_TRAILING_WHITESPACE ERROR_QUIET)
  if(NOT head STREQUAL commit)
    message(STATUS "Fetching ${name} ${tag} (${commit})")
    gs_run(COMMAND ${GIT} fetch -q --depth 1 origin ${commit} WORKING_DIRECTORY "${dir}")
    gs_run(COMMAND ${GIT} checkout -q --detach FETCH_HEAD WORKING_DIRECTORY "${dir}")
    gs_run(COMMAND ${GIT} rev-parse HEAD WORKING_DIRECTORY "${dir}" OUTPUT_VARIABLE head)
    if(NOT head STREQUAL commit)
      message(FATAL_ERROR "${name}: got ${head}, expected ${commit}.")
    endif()
  endif()
  gs_run(COMMAND ${GIT} status --porcelain WORKING_DIRECTORY "${dir}" OUTPUT_VARIABLE dirty)
  if(NOT dirty STREQUAL "")
    message(FATAL_ERROR "${name}: ${dir} has local changes:\n${dirty}")
  endif()
endfunction()

file(MAKE_DIRECTORY "${WORK_DIR}/src")
foreach(entry IN LISTS GS_SOURCES)
  string(REPLACE "|" ";" f "${entry}")
  list(GET f 0 name)
  list(GET f 1 url)
  list(GET f 2 tag)
  list(GET f 3 commit)
  gs_fetch(${name} ${url} ${tag} ${commit})
endforeach()
if(FETCH_ONLY)
  return()
endif()

if(NOT EXISTS "${CLANG}")
  message(FATAL_ERROR "No clang at ${CLANG}; pass -DCLANG=<path>.")
endif()

# The host, to tell native builds (configure checks run their test programs)
# from cross builds (checks that need a run use the values for the target).
cmake_host_system_information(RESULT host_arch QUERY OS_PLATFORM)
string(TOLOWER "${host_arch}" host_arch)
if(host_arch MATCHES "^(amd64|x64)$")
  set(host_arch x86_64)
elseif(host_arch STREQUAL "arm64")
  set(host_arch aarch64)
endif()

set(first ON)
foreach(target IN LISTS TARGETS)
  # Directory names follow the triple as clang spells it.
  gs_run(COMMAND "${CLANG}" --target=${target} -print-target-triple OUTPUT_VARIABLE triple)
  string(REGEX MATCH "^[^-]+" arch "${triple}")
  if(triple MATCHES "windows")
    set(system Windows)
  elseif(triple MATCHES "linux")
    set(system Linux)
  elseif(triple MATCHES "freebsd")
    set(system FreeBSD)
  else()
    message(FATAL_ERROR "${triple}: unsupported target.")
  endif()
  set(msvc OFF)
  if(triple MATCHES "-windows-msvc$")
    set(msvc ON)
  endif()

  set(tc "${WORK_DIR}/build/${triple}/toolchain.cmake")
  set(content "")
  if(NOT system STREQUAL CMAKE_HOST_SYSTEM_NAME OR NOT arch STREQUAL host_arch)
    string(APPEND content "set(CMAKE_SYSTEM_NAME ${system})\n")
    string(APPEND content "set(CMAKE_SYSTEM_PROCESSOR ${arch})\n")
  endif()
  string(APPEND content
    "set(CMAKE_C_COMPILER \"${CLANG}\")\n"
    "set(CMAKE_CXX_COMPILER \"${CLANGXX}\")\n"
    "set(CMAKE_OBJC_COMPILER \"${CLANG}\")\n"
    "set(CMAKE_OBJCXX_COMPILER \"${CLANGXX}\")\n"
    "set(CMAKE_ASM_COMPILER \"${CLANG}\")\n"
    "foreach(l C CXX OBJC OBJCXX ASM)\n"
    "  set(CMAKE_\${l}_COMPILER_TARGET ${triple})\n"
    "endforeach()\n"
    "foreach(k EXE SHARED MODULE)\n"
    "  set(CMAKE_\${k}_LINKER_FLAGS_INIT -fuse-ld=lld)\n"
    "endforeach()\n")
  file(WRITE "${tc}" "${content}")

  set(crts DLL)
  if(msvc)
    set(crts ${CRTS})
  endif()
  foreach(crt IN LISTS crts)
    foreach(linkage IN LISTS LINKAGES)
      set(bin "${WORK_DIR}/build/${triple}/${linkage}")
      if(msvc)
        string(APPEND bin "-${crt}")
      endif()
      if(msvc)
        message(STATUS "Building ${triple} ${linkage} (CRT ${crt})")
      else()
        message(STATUS "Building ${triple} ${linkage}")
      endif()
      gs_run(COMMAND "${CMAKE_COMMAND}" -S "${CMAKE_CURRENT_LIST_DIR}" -B "${bin}"
        -G Ninja "-DCMAKE_MAKE_PROGRAM=${NINJA}"
        "-DCMAKE_TOOLCHAIN_FILE=${tc}"
        -DCMAKE_BUILD_TYPE=Release
        "-DCMAKE_INSTALL_PREFIX=${PREFIX}/sysroot/gnustep"
        "-DLIBFFI_SOURCE_DIR=${WORK_DIR}/src/libffi"
        "-DLIBOBJC2_SOURCE_DIR=${WORK_DIR}/src/libobjc2"
        "-DROBIN_MAP_SOURCE_DIR=${WORK_DIR}/src/robin-map"
        "-DGNUSTEP_BASE_SOURCE_DIR=${WORK_DIR}/src/libs-base"
        "-DGNUSTEP_TRIPLE=${triple}"
        "-DGNUSTEP_LINKAGE=${linkage}"
        "-DGNUSTEP_CRT=${crt}"
        "-DGNUSTEP_INSTALL_HEADERS=${first}"
        ${icu_arg})
      gs_run(COMMAND "${CMAKE_COMMAND}" --build "${bin}")
      gs_run(COMMAND "${CMAKE_COMMAND}" --install "${bin}")
      set(first OFF)
    endforeach()
  endforeach()
endforeach()

# Record what the libraries were built from.
set(manifest "")
foreach(entry IN LISTS GS_SOURCES)
  string(REPLACE "|" " " line "${entry}")
  string(APPEND manifest "${line}\n")
endforeach()
file(WRITE "${PREFIX}/sysroot/gnustep/share/GNUstep/sources.txt" "${manifest}")
message(STATUS "GNUstep sysroot installed in ${PREFIX}/sysroot/gnustep")
