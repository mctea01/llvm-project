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
#   WORK_DIR      sources and build trees (default ./gnustep-work); a
#                 target's build trees are made again when CLANG, CLANGXX or
#                 RC changes
#   CLANG, CLANGXX  compilers (default <PREFIX>/bin/clang and clang++)
#   GIT, NINJA    programs (default git, ninja from PATH)
#   RC            llvm-rc, for the Windows resource files of the optional
#                 libraries (default llvm-rc next to CLANG); MinGW targets
#                 call it in windres mode through <WORK_DIR>/build/<triple>/
#                 bin/<triple>-windres
#   ICU           ON/OFF: use ICU (default: on for Windows targets, off elsewhere)
#   FETCH_ONLY    ON: only fetch and verify the sources
#
# Optional libraries (-D<NAME>=ON, all OFF by default; experimental):
#   ZLIB          zlib for gnustep-base (NSData gzip)
#   LIBXML2       libxml2 for gnustep-base (NSXML*, GSXML)
#   LIBXSLT       libxslt for gnustep-base (XSLT in GSXML); implies LIBXML2
#   LIBDISPATCH   libdispatch, using libobjc2's blocks runtime (Linux, and
#                 64-bit MSVC targets; skipped for MinGW and i686)
#   LIBCURL       libcurl for NSURLSession; implies LIBDISPATCH
#                 (TLS: Schannel on Windows, the system OpenSSL elsewhere;
#                 LIBCURL_TLS=OFF builds it without TLS)
#   COREBASE      gnustep-corebase (CoreFoundation); needs ICU, so it turns ICU
#                 on unless ICU is given (skipped for MinGW, which has no ICU)
#   GUI           gnustep-gui and gnustep-back (AppKit), with gdnc, gpbs and
#                 make_services; implies ZLIB and LIBXML2 (gnustep-gui uses
#                 NSXMLElement, which gnustep-base has only with libxml2) and
#                 builds libtiff and libpng
#   TOOLS         gnustep-base's command line tools (plmerge, plutil, defaults,
#                 autogsdoc, make_strings, ...); with the shared libraries.
#                 GUI together with GNUSTEP_MAKE turns them on
#   GNUSTEP_MAKE  gnustep-make, for building projects that have a GNUmakefile;
#                 generated here, without its configure script
#   GUI_BACKEND   auto (win32 + winlib on Windows, x11 + cairo elsewhere, from
#                 the system's X11 and cairo) or headless
# Each one is built with its upstream CMake (or, for the GNUstep libraries, the
# CMake files here) for every variant, so it follows LINKAGES and CRTS.
# LIBDISPATCH and LIBCURL need CMake 3.26, and ZLIB, LIBXML2, LIBXSLT and GUI
# need 3.24.
#
# Every source is a pinned commit; the script stops if a checkout differs.
cmake_minimum_required(VERSION 3.20)

# name, repository, tag, commit
set(GS_SOURCES
  "libffi|https://github.com/libffi/libffi.git|v3.5.2|e2eda0cf72a0598b44278cc91860ea402273fa29"
  "libobjc2|https://github.com/gnustep/libobjc2.git|v2.3|e877e782fb965c4e870d2ecf6aff58dddc6290ae"
  "robin-map|https://github.com/Tessil/robin-map.git|v1.4.1|bd14e6830a1474fed9d2d03f5c3b0683d818d540"
  "libs-base|https://github.com/gnustep/libs-base.git|base-1_32_0|15dd3752e86c84bbc10665d64a8b3a8fb0367cf1")

# Optional sources: option, name, repository, tag, commit. libs-corebase has
# no release since 0.1.1 (2012), so it is pinned to a commit of master.
set(GS_OPTIONAL_SOURCES
  "ZLIB|zlib|https://github.com/madler/zlib.git|v1.3.1|51b7f2abdade71cd9bb0e7a373ef2610ec6f9daf"
  "LIBXML2|libxml2|https://github.com/GNOME/libxml2.git|v2.13.5|de918d45e1b2276a28a4cd32bcf556bef65284e4"
  "LIBXSLT|libxslt|https://github.com/GNOME/libxslt.git|v1.1.42|165219e5a3fc79cc4f529785e6e60f19a4b9222a"
  "LIBDISPATCH|swift-corelibs-libdispatch|https://github.com/swiftlang/swift-corelibs-libdispatch.git|swift-6.4.4-RELEASE|024805abec6daa9cdda569fd736b9c7686dfd735"
  "LIBCURL|curl|https://github.com/curl/curl.git|curl-8_11_1|75a2079d5c28debb2eaa848ca9430f1fe0d7844c"
  "COREBASE|libs-corebase|https://github.com/gnustep/libs-corebase.git|master|67a6f90601e7b143f173d1403f9a381a6d968fc2"
  "GNUSTEP_MAKE|tools-make|https://github.com/gnustep/tools-make.git|make-2_9_4|14b3387a721c0bd74c83facb03a0b21bda2ea00f"
  "GUI|libtiff|https://gitlab.com/libtiff/libtiff.git|v4.7.0|9dff73bebc5661f2dace6f16e14cf9e857172f4e"
  "GUI|libpng|https://github.com/pnggroup/libpng.git|v1.6.44|f5e92d76973a7a53f517579bc95d61483bf108c0"
  "GUI|libs-gui|https://github.com/gnustep/libs-gui.git|gui-0_33_0|0f05c42f426b3f9ef5f49964429c53ebd0eea6eb"
  "GUI|libs-back|https://github.com/gnustep/libs-back.git|back-0_33_0|6e815e92b4892322e259d1fdc8a2f5307d29f3b7")

# Applications of gnustep-make need pl2link and plmerge.
if(GUI AND GNUSTEP_MAKE AND NOT DEFINED TOOLS)
  set(TOOLS ON)
endif()
foreach(o ZLIB LIBXML2 LIBXSLT LIBDISPATCH LIBCURL COREBASE GUI TOOLS GNUSTEP_MAKE)
  if(NOT ${o})
    set(${o} OFF)
  endif()
endforeach()
if(LIBXSLT)
  set(LIBXML2 ON)
endif()
if(LIBCURL)
  set(LIBDISPATCH ON)
endif()
if(GUI)
  set(ZLIB ON)
  set(LIBXML2 ON)
endif()
# Some optional libraries need a newer CMake than the base build:
# swift-corelibs-libdispatch asks for 3.26, and the C libraries built for
# them find the static zlib of a static variant through ZLIB_USE_STATIC_LIBS
# (3.24; older versions take the shared zlib).
if((LIBDISPATCH OR LIBCURL) AND CMAKE_VERSION VERSION_LESS 3.26)
  message(FATAL_ERROR "LIBDISPATCH and LIBCURL need CMake 3.26 or later (this is ${CMAKE_VERSION}).")
endif()
if((ZLIB OR LIBXML2 OR GUI) AND CMAKE_VERSION VERSION_LESS 3.24)
  message(FATAL_ERROR "ZLIB, LIBXML2, LIBXSLT and GUI need CMake 3.24 or later (this is ${CMAKE_VERSION}).")
endif()
if(COREBASE AND NOT DEFINED ICU)
  set(ICU ON)
endif()
if(NOT DEFINED LIBCURL_TLS)
  set(LIBCURL_TLS ON)
endif()
if(NOT GUI_BACKEND)
  set(GUI_BACKEND auto)
endif()
if(NOT GUI_BACKEND MATCHES "^(auto|headless)$")
  message(FATAL_ERROR "GUI_BACKEND must be auto or headless.")
endif()
foreach(entry IN LISTS GS_OPTIONAL_SOURCES)
  string(FIND "${entry}" "|" i)
  string(SUBSTRING "${entry}" 0 ${i} o)
  if(${o})
    math(EXPR i "${i} + 1")
    string(SUBSTRING "${entry}" ${i} -1 entry)
    list(APPEND GS_SOURCES "${entry}")
  endif()
endforeach()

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
# Paths come as the user's shell writes them: backslashes on Windows, and
# relative ones start at the directory the script runs in.  GIT and NINJA can
# also be names to look up on the PATH.
foreach(v PREFIX WORK_DIR CLANG CLANGXX RC GIT NINJA)
  if(${v})
    file(TO_CMAKE_PATH "${${v}}" ${v})
    if(NOT v MATCHES "^(GIT|NINJA)$" OR ${v} MATCHES "/")
      get_filename_component(${v} "${${v}}" ABSOLUTE BASE_DIR "${CMAKE_CURRENT_BINARY_DIR}")
    endif()
  endif()
endforeach()
if(NOT CLANG)
  set(CLANG "${PREFIX}/bin/clang${EXE}")
endif()
get_filename_component(CLANG_DIR "${CLANG}" DIRECTORY)
if(NOT CLANGXX)
  set(CLANGXX "${CLANG_DIR}/clang++${EXE}")
endif()
if(NOT RC AND EXISTS "${CLANG_DIR}/llvm-rc${EXE}")
  set(RC "${CLANG_DIR}/llvm-rc${EXE}")
endif()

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

# Builds one optional C library with its upstream CMake into <dir>/prefix.
function(gs_build_dep dir tc linkage crt name src)
  set(shared OFF)
  set(st ON)
  if(linkage STREQUAL "SHARED")
    set(shared ON)
    set(st OFF)
  endif()
  set(rt MultiThreadedDLL)
  if(crt STREQUAL "STATIC")
    set(rt MultiThreaded)
  endif()
  message(STATUS "  ${name}")
  gs_run(COMMAND "${CMAKE_COMMAND}" -S "${src}" -B "${dir}/${name}"
    -G Ninja "-DCMAKE_MAKE_PROGRAM=${NINJA}"
    "-DCMAKE_TOOLCHAIN_FILE=${tc}"
    -DCMAKE_BUILD_TYPE=Release
    "-DCMAKE_INSTALL_PREFIX=${dir}/prefix"
    "-DCMAKE_PREFIX_PATH=${dir}/prefix"
    -DCMAKE_INSTALL_LIBDIR=lib
    -DCMAKE_POSITION_INDEPENDENT_CODE=ON
    -DCMAKE_POLICY_DEFAULT_CMP0091=NEW
    -DCMAKE_POLICY_VERSION_MINIMUM=3.5
    "-DCMAKE_MSVC_RUNTIME_LIBRARY=${rt}"
    "-DBUILD_SHARED_LIBS=${shared}"
    "-DZLIB_USE_STATIC_LIBS=${st}"
    ${ARGN})
  gs_run(COMMAND "${CMAKE_COMMAND}" --build "${dir}/${name}")
  gs_run(COMMAND "${CMAKE_COMMAND}" --install "${dir}/${name}")
endfunction()

# The C libraries of one variant, in dependency order.
function(gs_build_deps dir tc linkage crt msvc system curl)
  set(sh ON)
  set(st OFF)
  if(linkage STREQUAL "STATIC")
    set(sh OFF)
    set(st ON)
  endif()
  if(ZLIB)
    # zlib 1.3.1's CMakeLists.txt renames zconf.h in its source tree, so it
    # builds from a copy and the checkout stays clean.
    if(NOT EXISTS "${dir}/zlib-src/CMakeLists.txt")
      file(COPY "${WORK_DIR}/src/zlib/" DESTINATION "${dir}/zlib-src"
        PATTERN ".git" EXCLUDE)
    endif()
    gs_build_dep("${dir}" "${tc}" ${linkage} ${crt} zlib "${dir}/zlib-src"
      -DZLIB_BUILD_EXAMPLES=OFF)
  endif()
  if(LIBXML2)
    set(iconv ON)
    if(system STREQUAL "Windows")
      set(iconv OFF)
    endif()
    gs_build_dep("${dir}" "${tc}" ${linkage} ${crt} libxml2 "${WORK_DIR}/src/libxml2"
      -DLIBXML2_WITH_PYTHON=OFF -DLIBXML2_WITH_PROGRAMS=OFF
      -DLIBXML2_WITH_TESTS=OFF -DLIBXML2_WITH_LZMA=OFF -DLIBXML2_WITH_ICU=OFF
      "-DLIBXML2_WITH_ICONV=${iconv}" "-DLIBXML2_WITH_ZLIB=${ZLIB}")
  endif()
  if(LIBXSLT)
    # libxslt.h includes <win32config.h> on every Windows target but MinGW;
    # its CMakeLists.txt provides that file only when CMake's MSVC is set,
    # which it is not for clang's GNU-style driver.  Point the include at
    # the source's copy, the file the MSVC branch would copy.
    set(xslt_flags "")
    if(msvc)
      set(xslt_flags "-DCMAKE_C_FLAGS=-I\"${WORK_DIR}/src/libxslt/libxslt\"")
    endif()
    gs_build_dep("${dir}" "${tc}" ${linkage} ${crt} libxslt "${WORK_DIR}/src/libxslt"
      -DLIBXSLT_WITH_PYTHON=OFF -DLIBXSLT_WITH_PROGRAMS=OFF
      -DLIBXSLT_WITH_TESTS=OFF -DLIBXSLT_WITH_CRYPTO=OFF "${xslt_flags}")
  endif()
  if(curl)
    set(tls -DCURL_ENABLE_SSL=OFF)
    if(LIBCURL_TLS AND system STREQUAL "Windows")
      set(tls -DCURL_USE_SCHANNEL=ON -DCURL_USE_OPENSSL=OFF)
    elseif(LIBCURL_TLS)
      set(tls -DCURL_USE_OPENSSL=ON)
    endif()
    gs_build_dep("${dir}" "${tc}" ${linkage} ${crt} curl "${WORK_DIR}/src/curl"
      "-DBUILD_STATIC_LIBS=${st}" -DBUILD_CURL_EXE=OFF -DBUILD_TESTING=OFF
      -DBUILD_EXAMPLES=OFF -DBUILD_LIBCURL_DOCS=OFF -DBUILD_MISC_DOCS=OFF
      -DENABLE_CURL_MANUAL=OFF -DCURL_USE_PKGCONFIG=OFF -DCURL_USE_LIBPSL=OFF
      -DCURL_USE_LIBSSH2=OFF -DCURL_BROTLI=OFF -DCURL_ZSTD=OFF -DUSE_NGHTTP2=OFF
      -DUSE_LIBIDN2=OFF -DCURL_DISABLE_LDAP=ON "-DCURL_ZLIB=${ZLIB}" ${tls})
  endif()
  if(GUI)
    gs_build_dep("${dir}" "${tc}" ${linkage} ${crt} libpng "${WORK_DIR}/src/libpng"
      "-DPNG_SHARED=${sh}" "-DPNG_STATIC=${st}" -DPNG_TESTS=OFF
      -DPNG_TOOLS=OFF -DPNG_EXECUTABLES=OFF -DPNG_FRAMEWORK=OFF
      # Man pages and pkg-config files are not needed; libpng 1.6.44 writes
      # the .pc files only for non-Windows targets but installs them unless
      # the host is Windows, so a Windows target built on Linux fails.
      -DSKIP_INSTALL_FILES=ON)
    gs_build_dep("${dir}" "${tc}" ${linkage} ${crt} libtiff "${WORK_DIR}/src/libtiff"
      -Dtiff-tools=OFF -Dtiff-tests=OFF -Dtiff-contrib=OFF -Dtiff-docs=OFF
      -Dtiff-deprecated=OFF -Dcxx=OFF -Dzlib=ON -Djpeg=OFF -Dold-jpeg=OFF
      -Djbig=OFF -Dlerc=OFF -Dlzma=OFF -Dzstd=OFF -Dwebp=OFF -Dlibdeflate=OFF)
  endif()
endfunction()

set(first ON)
foreach(target IN LISTS TARGETS)
  # Directory names follow the triple as clang spells it.
  gs_run(COMMAND "${CLANG}" --target=${target} -print-target-triple OUTPUT_VARIABLE triple)
  string(REGEX MATCH "^[^-]+" arch "${triple}")
  if(triple MATCHES "windows")
    set(system Windows)
  elseif(triple MATCHES "linux")
    set(system Linux)
  else()
    message(FATAL_ERROR "${triple}: unsupported target (Windows and Linux are supported).")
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
    "endforeach()\n"
    # sysroot/msvc may have no debug CRT, which the checks use by default.
    "set(CMAKE_TRY_COMPILE_CONFIGURATION Release)\n")
  # CMake enables the RC language for every MSVC target and looks for rc or
  # llvm-rc on the PATH only; zlib, libxml2, libcurl and libtiff add version
  # resources on MinGW too.  llvm-rc runs in windres mode under a name ending
  # in "windres" and takes the target from the name's prefix, as MinGW's CMake
  # rules and zlib's own rule call it.
  if(msvc OR (system STREQUAL "Windows" AND (ZLIB OR LIBXML2 OR LIBCURL OR GUI)))
    if(NOT RC)
      message(FATAL_ERROR "${triple}: no llvm-rc next to ${CLANG}; pass -DRC=<path to llvm-rc>.")
    endif()
    if(msvc)
      string(APPEND content "set(CMAKE_RC_COMPILER \"${RC}\")\n")
    else()
      set(windres "${WORK_DIR}/build/${triple}/bin/${triple}-windres${EXE}")
      # Made again on every run, so that it follows RC.
      file(MAKE_DIRECTORY "${WORK_DIR}/build/${triple}/bin")
      file(REMOVE "${windres}")
      file(CREATE_LINK "${RC}" "${windres}" COPY_ON_ERROR SYMBOLIC)
      string(APPEND content "set(CMAKE_RC_COMPILER \"${windres}\")\n")
    endif()
  endif()
  # A build tree keeps the compilers it was configured with and ignores a
  # changed toolchain file, so a run with another CLANG, CLANGXX or RC would
  # silently reuse the old ones.  Start this target's build trees over then.
  if(EXISTS "${tc}")
    file(READ "${tc}" old_content)
    if(NOT old_content STREQUAL content)
      message(STATUS "${triple}: compilers changed; removing the old build trees")
      file(GLOB old_trees LIST_DIRECTORIES true "${WORK_DIR}/build/${triple}/*")
      list(REMOVE_ITEM old_trees "${tc}" "${WORK_DIR}/build/${triple}/bin")
      if(old_trees)
        file(REMOVE_RECURSE ${old_trees})
      endif()
    endif()
  endif()
  file(WRITE "${tc}" "${content}")

  # libdispatch builds for Linux and 64-bit MSVC targets only: upstream has
  # no MinGW support and its Windows x86 build is broken (SR-14314).
  set(t_dispatch ${LIBDISPATCH})
  set(t_curl ${LIBCURL})
  if(t_dispatch AND triple MATCHES "windows" AND (NOT msvc OR arch MATCHES "^i[3-6]86$"))
    message(STATUS "${triple}: no libdispatch (and so no libcurl/NSURLSession) for this target")
    set(t_dispatch OFF)
    set(t_curl OFF)
  endif()
  # MinGW has no icu.h (the Windows SDK's), so gnustep-base has no ICU there
  # and gnustep-corebase, which needs it, is skipped.
  set(t_corebase ${COREBASE})
  if(t_corebase AND triple MATCHES "-windows-gnu$")
    message(STATUS "${triple}: no gnustep-corebase for this target (no ICU)")
    set(t_corebase OFF)
  endif()

  # Always passed, so that a build tree does not keep the last run's value.
  if(DEFINED ICU)
    set(t_icu ${ICU})
  elseif(system STREQUAL "Windows")
    set(t_icu ON)
  else()
    set(t_icu OFF)
  endif()

  set(crts DLL)
  if(msvc)
    set(crts ${CRTS})
  endif()
  set(first_of_target ON)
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
      set(dep_args "")
      if(ZLIB OR LIBXML2 OR t_curl OR GUI)
        gs_build_deps("${bin}-deps" "${tc}" ${linkage} ${crt} ${msvc} ${system} ${t_curl})
        list(APPEND dep_args "-DGNUSTEP_DEPS_PREFIX=${bin}-deps/prefix"
          "-DGNUSTEP_DEPS_SOURCE_DIR=${WORK_DIR}/src")
      endif()
      list(APPEND dep_args
        "-DGNUSTEP_WITH_ZLIB=${ZLIB}"
        "-DGNUSTEP_WITH_LIBXML2=${LIBXML2}"
        "-DGNUSTEP_WITH_LIBXSLT=${LIBXSLT}"
        "-DGNUSTEP_WITH_LIBDISPATCH=${t_dispatch}"
        "-DGNUSTEP_WITH_LIBCURL=${t_curl}"
        "-DGNUSTEP_WITH_COREBASE=${t_corebase}"
        "-DGNUSTEP_WITH_GUI=${GUI}"
        "-DGNUSTEP_WITH_TOOLS=${TOOLS}"
        "-DGNUSTEP_WITH_MAKE=${GNUSTEP_MAKE}"
        "-DGNUSTEP_MAKE_SOURCE_DIR=${WORK_DIR}/src/tools-make"
        "-DGNUSTEP_GUI_BACKEND=${GUI_BACKEND}"
        "-DGNUSTEP_REPLACE_ARCH_HEADERS=${first_of_target}")
      foreach(p "LIBDISPATCH|swift-corelibs-libdispatch" "COREBASE|libs-corebase"
                "GUI|libs-gui" "GUI|libs-back")
        string(REPLACE "|" ";" p "${p}")
        list(GET p 0 o)
        list(GET p 1 n)
        if(${o})
          string(TOUPPER "${n}" v)
          string(REGEX REPLACE "^(LIBS-|SWIFT-CORELIBS-)" "" v "${v}")
          list(APPEND dep_args "-DGNUSTEP_${v}_SOURCE_DIR=${WORK_DIR}/src/${n}")
        endif()
      endforeach()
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
        "-DGNUSTEP_ICU=${t_icu}"
        ${dep_args})
      gs_run(COMMAND "${CMAKE_COMMAND}" --build "${bin}")
      gs_run(COMMAND "${CMAKE_COMMAND}" --install "${bin}")
      set(first OFF)
      set(first_of_target OFF)
    endforeach()
  endforeach()
endforeach()

# Record what the libraries were built from.  Runs for other targets or with
# other options add to the file; a source they share is listed as last built.
set(sources_txt "${PREFIX}/sysroot/gnustep/share/GNUstep/sources.txt")
set(lines "")
if(EXISTS "${sources_txt}")
  file(STRINGS "${sources_txt}" lines)
endif()
foreach(entry IN LISTS GS_SOURCES)
  string(REPLACE "|" " " line "${entry}")
  string(REGEX MATCH "^[^ ]+ " name "${line}")
  list(FILTER lines EXCLUDE REGEX "^${name}")
  list(APPEND lines "${line}")
endforeach()
list(JOIN lines "\n" manifest)
file(WRITE "${sources_txt}" "${manifest}\n")
message(STATUS "GNUstep sysroot installed in ${PREFIX}/sysroot/gnustep")
