# build_llvm_full.cmake
# 執行方式（在 D:\source 下，使用既有的 clang-cl / lld-link 與 ninja）:
#   pwsh -File llvm-project/portable-toolchain/setup-sysroot.ps1 -Prefix D:/Toolchain -AcceptLicense -Arch x64,x86,arm64 -DebugLibs
#   cmake -B build -S llvm-project/llvm -G Ninja -C llvm-project/portable-toolchain/build_llvm_full.cmake
#   ninja -C build install
#   pwsh -File llvm-project/portable-toolchain/post-install.ps1 -Prefix D:/Toolchain

set(CMAKE_INSTALL_PREFIX "D:/Toolchain" CACHE PATH "")
set(CMAKE_BUILD_TYPE "Release" CACHE STRING "")

# 宿主編譯器：用 clang-cl + lld-link 建置，Full LTO 才能運作
set(CMAKE_C_COMPILER "clang-cl" CACHE STRING "")
set(CMAKE_CXX_COMPILER "clang-cl" CACHE STRING "")
set(CMAKE_LINKER "lld-link" CACHE STRING "")
set(LLVM_ENABLE_LLD ON CACHE BOOL "")
# 前三項為 CMake 對 clang-cl 的預設值。LLVM 的 PCH 會被定義了不同巨集
# (LLVM_BUILD_STATIC 等) 的目標重用，clang-cl 會對此大量發出無害的
# -Wclang-cl-pch 警告，這裡關掉。
set(CMAKE_C_FLAGS "/DWIN32 /D_WINDOWS -Wno-clang-cl-pch" CACHE STRING "")
set(CMAKE_CXX_FLAGS "/DWIN32 /D_WINDOWS /GR /EHsc -Wno-clang-cl-pch" CACHE STRING "")

# 1. 編譯器與工具
set(LLVM_ENABLE_PROJECTS "clang;clang-tools-extra;lld;lldb;mlir;polly;flang" CACHE STRING "")

# 2. 執行期函式庫
# 主機 (x86_64 MSVC) 用的 runtimes。各目標實際建置哪些 runtimes 由
# RUNTIMES_<triple>_LLVM_ENABLE_RUNTIMES 決定（第 10 節）。
# MSVC 目標的 libc++ 使用 vcruntime ABI，libcxxabi / libunwind 不支援 windows-msvc。
# flang 需要 flang-rt 才能連結 Fortran 程式。
set(LLVM_ENABLE_RUNTIMES "compiler-rt;libcxx;openmp;flang-rt" CACHE STRING "")

# 3. 目標架構與各目標的 builtins / runtimes
set(LLVM_TARGETS_TO_BUILD "all" CACHE STRING "")
# 要建置 builtins / runtimes 的 MSVC 與 GPU 目標在檔尾的 runtimes_targets.cmake 設定
# (需要第 8 節的 Python3_EXECUTABLE，所以放在最後 include)。

# 4. 動態 CRT (/MD)，bin\ 內附 Redist DLL
set(CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreadedDLL" CACHE STRING "")

# 5. 工具鏈預設行為
# MSVC 目標的 lld-link / ld.lld 自動選擇由 patch 處理；這裡讓其他目標也預設 lld。
set(CLANG_DEFAULT_LINKER "lld" CACHE STRING "")
# LLVM_USE_LINKER跟CLANG_DEFAULT_LINKER不能同時啟用 會被檢測為LLVM_USE_LINKER跟LLVM_ENABLE_LLD都啟用而配置失敗
set(CLANG_DEFAULT_RTLIB "compiler-rt" CACHE STRING "")
# lld-link 與 ld.lld --msvc-coff 預設使用 fat LTO 物件內的 bitcode（MinGW 模式不變）。
# 單次連結可用 /fat-lto-objects:no、--no-fat-lto-objects 或 clang 的 -fno-fat-lto-objects 關閉。
set(LLD_DEFAULT_FAT_LTO_OBJECTS ON CACHE BOOL "")
set(LLVM_ENABLE_MODULES ON CACHE BOOL "")
set(CLANG_DEFAULT_OBJCOPY "llvm-objcopy" CACHE STRING "")
# CLANG_DEFAULT_CXX_STDLIB 只接受 ""、libstdc++、libc++；MSVC 目標本來就用 MSVC STL，保持空值。

# clang 別名：as 與 <triple>-as 進入 GNU as 相容模式
set(CLANG_LINKS_TO_CREATE "clang++;clang-cl;clang-cpp;as;x86_64-pc-windows-msvc-as" CACHE STRING "")
# 安裝 windres、ar、nm、objcopy 等 binutils 名稱
set(LLVM_INSTALL_BINUTILS_SYMLINKS ON CACHE BOOL "")
set(LLVM_INSTALL_CCTOOLS_SYMLINKS OFF CACHE BOOL "")

# 6. LTO 與記憶體
set(LLVM_ENABLE_LTO "Full" CACHE STRING "")
# builtins 與 runtimes 的 LTO（預設 Full + fat LTO 物件）在 runtimes_targets.cmake
# 依目標設定（PORTABLE_RUNTIMES_LTO / PORTABLE_RUNTIMES_FAT_LTO）。舊版曾把
# -flto 與 LLVM_ENABLE_LTO 放進 RUNTIMES_CMAKE_ARGS，會蓋掉每個目標的
# CMAKE_C/CXX_FLAGS（含 GPU 目標），這裡從既有快取移除。
if(RUNTIMES_CMAKE_ARGS)
  list(FILTER RUNTIMES_CMAKE_ARGS EXCLUDE REGEX
    "^-D(LLVM_ENABLE_LTO|LLVM_ENABLE_FATLTO)(:[A-Z]+)?=|^-DCMAKE_(C|CXX)_FLAGS(:[A-Z]+)?=-flto(=[a-z]+)?$")
  set(RUNTIMES_CMAKE_ARGS "${RUNTIMES_CMAKE_ARGS}" CACHE STRING "" FORCE)
endif()
set(LLVM_PARALLEL_LINK_JOBS "4" CACHE STRING "")

# 6.1 PGO（預設關閉）。通常由 build-pgo.ps1 設定，也可手動在 -C 前指定：
#   -DPORTABLE_PGO=IR      插樁建置（只建 clang、lld，不用 LTO，不建 runtimes）
#   -DPORTABLE_PGO=CSIR    情境敏感插樁（需同時給 PORTABLE_PGO_PROFILE，保留 LTO）
#   -DPORTABLE_PGO_PROFILE=<合併後的 .profdata>  以設定檔最佳化正式建置
# 插樁建置請用獨立的 build 目錄。
set(PORTABLE_PGO "OFF" CACHE STRING "Instrument clang and lld for PGO: OFF, IR or CSIR")
set(PORTABLE_PGO_PROFILE "" CACHE FILEPATH "Merged .profdata used to optimize the toolchain")
string(TOUPPER "${PORTABLE_PGO}" _pgo)
if(NOT _pgo MATCHES "^(OFF|IR|CSIR)$")
  message(FATAL_ERROR "PORTABLE_PGO must be OFF, IR or CSIR, not '${PORTABLE_PGO}'")
endif()
if(_pgo STREQUAL "CSIR" AND NOT PORTABLE_PGO_PROFILE)
  message(FATAL_ERROR "PORTABLE_PGO=CSIR needs PORTABLE_PGO_PROFILE (the IR profile)")
endif()
if(PORTABLE_PGO_PROFILE)
  file(TO_CMAKE_PATH "${PORTABLE_PGO_PROFILE}" _pgo_profile)
  if(NOT EXISTS "${_pgo_profile}")
    message(FATAL_ERROR "PORTABLE_PGO_PROFILE not found: ${_pgo_profile}")
  endif()
  set(LLVM_PROFDATA_FILE "${_pgo_profile}" CACHE FILEPATH "" FORCE)
  set(_PORTABLE_PGO_SET_PROFDATA ON CACHE INTERNAL "")
elseif(_PORTABLE_PGO_SET_PROFDATA)
  # 先前由 PORTABLE_PGO_PROFILE 設定，現在清空就一併移除
  unset(LLVM_PROFDATA_FILE CACHE)
  unset(_PORTABLE_PGO_SET_PROFDATA CACHE)
endif()
if(NOT _pgo STREQUAL "OFF")
  set(LLVM_BUILD_INSTRUMENTED "${_pgo}" CACHE STRING "" FORCE)
  set(LLVM_ENABLE_PROJECTS "clang;lld" CACHE STRING "" FORCE)
  set(LLVM_ENABLE_RUNTIMES "" CACHE STRING "" FORCE)
  if(_pgo STREQUAL "IR")
    # IR 插樁在 LTO 前置階段進行，與正式建置的 Full LTO 相容；關掉 LTO 縮短建置時間。
    # CSIR 的插樁在 LTO 後端，必須保留與正式建置相同的 LTO 模式。
    set(LLVM_ENABLE_LTO OFF CACHE STRING "" FORCE)
  endif()
endif()

# 7. 依賴庫
set(DEP_DIR "D:/source/LLVM")

set(LLVM_ENABLE_LZMA "FORCE_ON" CACHE STRING "")
set(LIBLZMA_INCLUDE_DIR "${DEP_DIR}/include" CACHE PATH "")
set(LIBLZMA_LIBRARY "${DEP_DIR}/lib/lzma.lib" CACHE FILEPATH "")

# 主機與 runtimes 共用 xwin 的 winsysroot。先確定安裝完整，再覆寫舊的 VS 快取。
set(PORTABLE_MSVC_SYSROOT "${CMAKE_INSTALL_PREFIX}/sysroot/msvc" CACHE PATH "xwin winsysroot")
set(_root "${PORTABLE_MSVC_SYSROOT}")
# -C 在 project() 前執行。若 setup 使用自訂 -HostArch，請在 -C 前指定 -DPORTABLE_MSVC_HOST_ARCH=...。
if(PORTABLE_MSVC_HOST_ARCH)
  set(_host "${PORTABLE_MSVC_HOST_ARCH}")
elseif(DEFINED ENV{PROCESSOR_ARCHITEW6432} AND NOT "$ENV{PROCESSOR_ARCHITEW6432}" STREQUAL "")
  set(_host "$ENV{PROCESSOR_ARCHITEW6432}")
elseif(DEFINED ENV{PROCESSOR_ARCHITECTURE})
  set(_host "$ENV{PROCESSOR_ARCHITECTURE}")
else()
  set(_host "${CMAKE_HOST_SYSTEM_PROCESSOR}")
endif()
string(TOLOWER "${_host}" _host)
if(_host MATCHES "^(amd64|x86_64|x64)$")
  set(_host "x64")
  set(_dia_sub "/amd64")
elseif(_host MATCHES "^(x86|i[3-6]86)$")
  set(_host "x86")
  set(_dia_sub "")
elseif(_host MATCHES "^(arm64|aarch64)$")
  set(_host "arm64")
  set(_dia_sub "/arm64")
elseif(_host STREQUAL "arm")
  set(_dia_sub "/arm")
else()
  message(FATAL_ERROR "Unknown host '${_host}'. Set PORTABLE_MSVC_HOST_ARCH to x64, x86, arm64 or arm.")
endif()

set(LLVM_WINSYSROOT "${_root}" CACHE STRING "Host clang-cl and lld-link sysroot" FORCE)
# 依實際安裝目錄決定預設值，可在 -C 前指定 -DLLVM_ENABLE_DIA_SDK=ON 或 OFF。
set(_dia "${_root}/DIA SDK")
if(DEFINED LLVM_ENABLE_DIA_SDK)
  set(_use_dia "${LLVM_ENABLE_DIA_SDK}")
elseif(IS_DIRECTORY "${_dia}")
  set(_use_dia ON)
else()
  set(_use_dia OFF)
endif()
if(_use_dia)
  set(_guid "${_dia}/lib${_dia_sub}/diaguids.lib")
  foreach(_file IN ITEMS "${_dia}/include/dia2.h" "${_dia}/include/diacreate.h"
                         "${_dia}/include/cvconst.h" "${_guid}" "${_dia}/bin${_dia_sub}/msdia140.dll")
    if(NOT EXISTS "${_file}")
      message(FATAL_ERROR "Missing ${_file}. Run setup-sysroot.ps1 again.")
    endif()
  endforeach()
  set(LLVM_ENABLE_DIA_SDK ON CACHE BOOL "Enable Microsoft DIA" FORCE)
  set(MSVC_DIA_SDK_DIR "${_dia}" CACHE PATH "DIA from xwin catalog" FORCE)
  set(DIASDK_INCLUDE_DIR "${_dia}/include" CACHE PATH "DIA headers" FORCE)
  set(DIASDK_LIBRARIES "${_guid}" CACHE FILEPATH "DIA GUID library" FORCE)
else()
  set(LLVM_ENABLE_DIA_SDK OFF CACHE BOOL "Enable Microsoft DIA" FORCE)
  unset(MSVC_DIA_SDK_DIR CACHE)
  unset(DIASDK_INCLUDE_DIR CACHE)
  unset(DIASDK_LIBRARIES CACHE)
  set(_dia "disabled")
endif()

# LLVM 在編譯器初始檢查之後才加入 /winsysroot。先為 CMake 探測提供標頭與程式庫。
file(GLOB _vc_dirs LIST_DIRECTORIES true "${_root}/VC/Tools/MSVC/[0-9]*")
file(GLOB _sdk_dirs LIST_DIRECTORIES true "${_root}/Windows Kits/10/Lib/[0-9]*")
if(NOT _vc_dirs OR NOT _sdk_dirs)
  message(FATAL_ERROR "Missing CRT or Windows SDK below ${_root}")
endif()
list(SORT _vc_dirs COMPARE NATURAL ORDER DESCENDING)
list(SORT _sdk_dirs COMPARE NATURAL ORDER DESCENDING)
list(GET _vc_dirs 0 _vc)
list(GET _sdk_dirs 0 _sdk)
get_filename_component(_sdk_ver "${_sdk}" NAME)
set(_inc "${_root}/Windows Kits/10/Include/${_sdk_ver}")
if(_use_dia AND NOT EXISTS "${_vc}/include/atlbase.h")
  message(FATAL_ERROR "Missing ATL. Re-run setup-sysroot.ps1 with xwin 0.10.0.")
endif()
if(CMAKE_HOST_WIN32)
  set(ENV{INCLUDE} "${_vc}/include;${_inc}/ucrt;${_inc}/shared;${_inc}/um;${_inc}/winrt;$ENV{INCLUDE}")
  set(ENV{LIB} "${_vc}/lib/${_host};${_sdk}/um/${_host};${_sdk}/ucrt/${_host};$ENV{LIB}")
endif()
message(STATUS "MSVC host architecture: ${_host}, DIA SDK: ${_dia}")

set(LLVM_ENABLE_ZLIB "FORCE_ON" CACHE STRING "")
set(ZLIB_INCLUDE_DIR "${DEP_DIR}/include" CACHE PATH "")
set(ZLIB_LIBRARY "${DEP_DIR}/lib/zlib.lib" CACHE FILEPATH "")

set(LLVM_ENABLE_ZSTD "FORCE_ON" CACHE STRING "")
set(LLVM_USE_STATIC_ZSTD OFF CACHE BOOL "")
set(zstd_INCLUDE_DIR "${DEP_DIR}/include" CACHE PATH "")
set(zstd_STATIC_LIBRARY "${DEP_DIR}/lib/zstd_static.lib" CACHE FILEPATH "")
set(zstd_LIBRARY "${DEP_DIR}/lib/zstd.lib" CACHE FILEPATH "")

set(LLVM_ENABLE_LIBXML2 "FORCE_ON" CACHE STRING "")
set(LIBXML2_INCLUDE_DIR "${DEP_DIR}/include/libxml2" CACHE PATH "")
set(LIBXML2_LIBRARY "${DEP_DIR}/lib/libxml2.lib" CACHE FILEPATH "")
set(LIBXML2_LIBRARIES "${DEP_DIR}/lib/libxml2.lib;${DEP_DIR}/lib/libiconv.lib;${DEP_DIR}/lib/icuuc.lib;ws2_32.lib;bcrypt.lib" CACHE STRING "")

# 8. LLDB 腳本
set(LLDB_ENABLE_PYTHON ON CACHE BOOL "")
# lldb Python路徑預設硬編碼 需要使其使用時尋找
set(LLDB_EMBED_PYTHON_HOME OFF CACHE BOOL "" FORCE)
set(LLDB_RELOCATABLE_PYTHON ON CACHE BOOL "" FORCE)
set(LLVM_USE_RELATIVE_PATHS_IN_FILES ON CACHE BOOL "")
set(LLVM_USE_RELATIVE_PATHS_IN_DEBUG_INFO ON CACHE BOOL "")

set(LLDB_ENABLE_LUA ON CACHE BOOL "")
set(LUA_INCLUDE_DIR "${DEP_DIR}/include/lua55" CACHE PATH "")
set(LUA_LIBRARIES "${DEP_DIR}/lib/liblua55.lib" CACHE FILEPATH "")

# 9. 關閉測試與範例
set(LLVM_INCLUDE_TESTS OFF CACHE BOOL "")
set(LLVM_INCLUDE_EXAMPLES OFF CACHE BOOL "")
set(LLVM_INCLUDE_BENCHMARKS OFF CACHE BOOL "")
set(CLANG_INCLUDE_TESTS OFF CACHE BOOL "")
set(LLDB_INCLUDE_TESTS OFF CACHE BOOL "")
set(MLIR_INCLUDE_TESTS OFF CACHE BOOL "")
set(FLANG_INCLUDE_TESTS OFF CACHE BOOL "")

# 10. 各 MSVC / GPU 目標的 builtins 與 runtimes（PGO 插樁建置不需要）
if(_pgo STREQUAL "OFF")
  include("${CMAKE_CURRENT_LIST_DIR}/runtimes_targets.cmake")
endif()
