# runtimes_targets.cmake
# 由 build_llvm_full.cmake 在檔尾 include。為每個支援的 MSVC 目標與 GPU 目標
# 設定 compiler-rt builtins 與 LLVM runtimes。
#
# 可在 cmake 命令列覆寫（-D 要寫在 -C build_llvm_full.cmake 之前）：
#   -DPORTABLE_MSVC_SYSROOT=<xwin winsysroot 目錄>  (預設 <安裝前綴>/sysroot/msvc)
#   -DPORTABLE_MSVC_TARGETS="x86_64-pc-windows-msvc;..."
#   -DPORTABLE_GPU_TARGETS="amdgcn-amd-amdhsa;nvptx64-nvidia-cuda"  (設為空字串可關閉 GPU)
#   -DPORTABLE_GPU_FLANG_RT=OFF                      (GPU 不建置 flang-rt)
#   -DPORTABLE_RUNTIMES_LTO=Full|Thin|OFF            (MSVC 目標 builtins/runtimes 的 LTO，預設 Full)
#   -DPORTABLE_RUNTIMES_FAT_LTO=OFF                  (不產生 fat LTO 物件，改成純 bitcode)
#
# 各目標建置內容：
#   x86_64-pc-windows-msvc   builtins + compiler-rt, libc++, OpenMP, flang-rt
#   aarch64-pc-windows-msvc  builtins + compiler-rt, libc++, OpenMP, flang-rt
#   i686-pc-windows-msvc     builtins + compiler-rt, libc++, OpenMP (flang 不支援 32 位元 Windows)
#   arm64ec-pc-windows-msvc  builtins (xwin 不提供 ARM64EC CRT，其餘 runtimes 無法連結)
#   amdgcn-amd-amdhsa        builtins + compiler-rt, libc, libc++/libc++abi, OpenMP 裝置端, libclc, flang-rt
#   nvptx64-nvidia-cuda      同上
# armv7/thumbv7-pc-windows-msvc 未列入：compiler-rt 的 builtins 對 MSVC ARM32 沒有
# 原始碼清單，Windows SDK 10.0.26100 起也不再提供 ARM32 程式庫。

# -C 快取腳本沒有 cmake_minimum_required，CMake 3.x 下 if(... IN_LIST ...) 需要
# CMP0057（CMake 4 起固定為 NEW）。
cmake_policy(SET CMP0057 NEW)

set(PORTABLE_MSVC_SYSROOT "${CMAKE_INSTALL_PREFIX}/sysroot/msvc" CACHE PATH
  "xwin winsysroot used to build the MSVC runtimes (empty: use INCLUDE/LIB of the host environment)")
set(PORTABLE_MSVC_TARGETS
  "x86_64-pc-windows-msvc;i686-pc-windows-msvc;aarch64-pc-windows-msvc;arm64ec-pc-windows-msvc"
  CACHE STRING "MSVC targets to build builtins/runtimes for")
set(PORTABLE_GPU_TARGETS "amdgcn-amd-amdhsa;nvptx64-nvidia-cuda" CACHE STRING
  "GPU targets to build builtins/runtimes for")
option(PORTABLE_GPU_FLANG_RT "Build flang-rt for the GPU targets" ON)

set(PORTABLE_RUNTIMES_LTO "Full" CACHE STRING
  "LTO mode for the MSVC builtins and runtimes: Full, Thin or OFF")
option(PORTABLE_RUNTIMES_FAT_LTO
  "Build the MSVC builtins and runtimes as fat LTO objects (native code plus bitcode)" ON)

# 多個 MSVC 目標的 libc++/OpenMP 會安裝同名檔案，必須分目錄
# (lib/<triple>/、include/<triple>/、lib/clang/<ver>/lib/<triple>/)。
# Windows 主機的預設值是 OFF，這裡強制開啟。
set(LLVM_ENABLE_PER_TARGET_RUNTIME_DIR ON CACHE BOOL "" FORCE)

set(_runtime_targets "")
set(_builtin_targets "")
set(_mt_targets "")

# ---------------------------------------------------------------------------
# MSVC 目標
# ---------------------------------------------------------------------------
set(_sysroot "${PORTABLE_MSVC_SYSROOT}")
string(REPLACE "\\" "/" _sysroot "${_sysroot}")
if(_sysroot MATCHES " ")
  message(FATAL_ERROR "PORTABLE_MSVC_SYSROOT must not contain spaces: ${_sysroot}")
endif()
if(NOT PORTABLE_MSVC_TARGETS)
  set(_sysroot "")
endif()
if(_sysroot)
  file(GLOB _sdk_lib_dirs LIST_DIRECTORIES true "${_sysroot}/Windows Kits/10/Lib/*")
  file(GLOB _crt_dirs LIST_DIRECTORIES true "${_sysroot}/VC/Tools/MSVC/*")
  if(NOT _sdk_lib_dirs OR NOT _crt_dirs)
    message(FATAL_ERROR
      "MSVC sysroot not found or incomplete: ${_sysroot}\n"
      "Create it first (it is also used by the installed toolchain):\n"
      "  pwsh -File portable-toolchain/setup-sysroot.ps1 -Prefix ${CMAKE_INSTALL_PREFIX} -AcceptLicense -Arch x64,x86,arm64\n"
      "or pass -DPORTABLE_MSVC_SYSROOT=<dir>.")
  endif()
  list(SORT _sdk_lib_dirs)
  list(GET _sdk_lib_dirs -1 _sdk_lib)
  list(SORT _crt_dirs)
  list(GET _crt_dirs -1 _crt)
endif()

foreach(t IN LISTS PORTABLE_MSVC_TARGETS)
  if(t MATCHES "^x86_64-")
    set(_ms x64)
    set(_bits 64)
    set(_rt "compiler-rt;libcxx;openmp;flang-rt")
  elseif(t MATCHES "^i[3-6]86-")
    set(_ms x86)
    set(_bits 32)
    set(_rt "compiler-rt;libcxx;openmp")
  elseif(t MATCHES "^arm64ec-")
    set(_ms arm64)
    set(_bits 64)
    set(_rt "")
  elseif(t MATCHES "^aarch64-")
    set(_ms arm64)
    set(_bits 64)
    set(_rt "compiler-rt;libcxx;openmp;flang-rt")
  else()
    message(FATAL_ERROR "Unsupported MSVC target in PORTABLE_MSVC_TARGETS: ${t}")
  endif()

  list(APPEND _builtin_targets ${t})
  # builtins 與 runtimes 全部以 LTO 建置。fat LTO 物件同時帶原生碼與 bitcode：
  # 不用 LTO 的連結照常使用原生碼，lld-link /fat-lto-objects 或 ld.lld
  # --fat-lto-objects 才會改用 bitcode。compiler-rt 與 flang-rt 原本強制
  # -fno-lto，改為 fat LTO 時會保留 LTO（見 compiler-rt/flang-rt 的 CMake）。
  foreach(_p BUILTINS RUNTIMES)
    set(${_p}_${t}_LLVM_ENABLE_LTO "${PORTABLE_RUNTIMES_LTO}" CACHE STRING "" FORCE)
    set(${_p}_${t}_LLVM_ENABLE_FATLTO "${PORTABLE_RUNTIMES_FAT_LTO}" CACHE BOOL "" FORCE)
  endforeach()
  if(_rt)
    list(APPEND _runtime_targets ${t})
    set(RUNTIMES_${t}_LLVM_ENABLE_RUNTIMES "${_rt}" CACHE STRING "")
    # libomp.dll 與 c++.dll 預設裝到 bin/，各架構同名會互相覆蓋。主機架構
    # (x86_64) 保留在 bin/，其他架構改裝到 bin/<triple>/；import library 本來
    # 就在 lib/<triple>/。
    if(NOT t MATCHES "^x86_64-")
      set(RUNTIMES_${t}_CMAKE_INSTALL_BINDIR "bin/${t}" CACHE STRING "")
    endif()
    # CRT：runtimes 一律明確用 /MD（不依賴 CMake 預設值）。compiler-rt 會自行
    # 改成 /MT 或 /Zl，flang-rt 自己建 /MT、/MTd、/MD、/MDd 四種。
    set(RUNTIMES_${t}_CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreadedDLL" CACHE STRING "" FORCE)
    if("libcxx" IN_LIST _rt)
      # libc++ 三種：主建置 c++.dll 與 lib/<triple>/libc++.lib（皆 /MD，只給
      # /MD 程式用），以及 mt multilib 的 lib/<triple>/mt/libc++.lib（/MT 靜態）。
      # 主建置同時有 DLL 與靜態庫，__config_site 預設 dllimport；/MD 程式連結
      # 靜態 libc++.lib 時要加 -D_LIBCPP_DISABLE_VISIBILITY_ANNOTATIONS。
      set(RUNTIMES_${t}_LIBCXX_ENABLE_SHARED ON CACHE BOOL "" FORCE)
      set(RUNTIMES_${t}_LIBCXX_ENABLE_STATIC ON CACHE BOOL "" FORCE)
      list(APPEND _mt_targets ${t})
      set(RUNTIMES_${t}+mt_LLVM_ENABLE_RUNTIMES "libcxx" CACHE STRING "" FORCE)
      set(RUNTIMES_${t}+mt_CMAKE_MSVC_RUNTIME_LIBRARY "MultiThreaded" CACHE STRING "" FORCE)
      set(RUNTIMES_${t}+mt_LIBCXX_ENABLE_SHARED OFF CACHE BOOL "" FORCE)
      set(RUNTIMES_${t}+mt_LIBCXX_ENABLE_STATIC ON CACHE BOOL "" FORCE)
    endif()
  endif()

  if(_sysroot)
    # Runtimes that link DLLs need this architecture's CRT and SDK import libraries.
    if(_rt)
      foreach(_d "${_crt}/lib/${_ms}" "${_sdk_lib}/um/${_ms}" "${_sdk_lib}/ucrt/${_ms}")
        if(NOT EXISTS "${_d}")
          message(FATAL_ERROR
            "MSVC sysroot has no ${_ms} libraries for ${t}: ${_d}\n"
            "Add the architecture with:\n"
            "  pwsh -File portable-toolchain/setup-sysroot.ps1 -Prefix ${CMAKE_INSTALL_PREFIX} -AcceptLicense -Arch ${_ms}\n"
            "or remove ${t} from PORTABLE_MSVC_TARGETS.")
        endif()
      endforeach()
    endif()
    # clang-cl compiles with the sysroot headers; lld-link (called directly by
    # CMake) searches the sysroot libraries for /machine of each target. The
    # _INIT variables keep the defaults CMake adds (/DWIN32, /EHsc, /machine:...).
    set(_cflags "/winsysroot ${_sysroot}")
    set(_lflags "/winsysroot:${_sysroot}")
    foreach(_p BUILTINS RUNTIMES)
      foreach(_lang C CXX ASM)
        set(${_p}_${t}_CMAKE_${_lang}_FLAGS_INIT "${_cflags}" CACHE STRING "")
      endforeach()
      foreach(_kind EXE SHARED MODULE)
        set(${_p}_${t}_CMAKE_${_kind}_LINKER_FLAGS_INIT "${_lflags}" CACHE STRING "")
      endforeach()
    endforeach()
  endif()

  # OpenMP assembles z_Windows_NT-586_asm.asm with MASM on x86/x64. Use the
  # llvm-ml built here instead of ml/ml64 from Visual Studio (32-bit ml.exe is
  # not on PATH in an x64 developer prompt, and the portable build needs none).
  if("openmp" IN_LIST _rt)
    set(RUNTIMES_${t}_CMAKE_ASM_MASM_COMPILER "${CMAKE_BINARY_DIR}/bin/llvm-ml.exe" CACHE FILEPATH "")
    set(RUNTIMES_${t}_CMAKE_ASM_MASM_FLAGS_INIT "-m${_bits}" CACHE STRING "")
  endif()
endforeach()

# ---------------------------------------------------------------------------
# GPU 目標
# ---------------------------------------------------------------------------
foreach(t IN LISTS PORTABLE_GPU_TARGETS)
  if(t MATCHES "^amdgcn-")
    set(_cache_name AMDGPU)
  elseif(t MATCHES "^nvptx64-")
    set(_cache_name NVPTX)
  else()
    message(FATAL_ERROR "Unsupported GPU target in PORTABLE_GPU_TARGETS: ${t}")
  endif()
  set(_rt "compiler-rt;libc;libcxx;libcxxabi;openmp;libclc")
  if(PORTABLE_GPU_FLANG_RT)
    list(APPEND _rt flang-rt)
    set(RUNTIMES_${t}_FLANG_RT_LIBC_PROVIDER llvm CACHE STRING "")
    set(RUNTIMES_${t}_FLANG_RT_LIBCXX_PROVIDER llvm CACHE STRING "")
  endif()
  list(APPEND _builtin_targets ${t})
  list(APPEND _runtime_targets ${t})
  set(RUNTIMES_${t}_LLVM_ENABLE_RUNTIMES "${_rt}" CACHE STRING "")
  # Upstream configuration for GPU compiler-rt (builtins, profile) and libc++.
  set(RUNTIMES_${t}_CACHE_FILES
    "${CMAKE_SOURCE_DIR}/../compiler-rt/cmake/caches/${_cache_name}.cmake;${CMAKE_SOURCE_DIR}/../libcxx/cmake/caches/${_cache_name}.cmake"
    CACHE STRING "")
  foreach(_p BUILTINS RUNTIMES)
    # The GPU sub-builds use the GNU style clang driver and produce ELF/bitcode
    # archives (libc.a, libompdevice.a, ...). Without this, CMake on a Windows
    # host would pick the Windows platform rules (.lib/.obj names, MSVC runtime
    # flags) that the GPU toolchains do not look for. Linux is the platform these
    # builds are developed and tested with upstream.
    set(${_p}_${t}_CMAKE_SYSTEM_NAME Linux CACHE STRING "")
    # GPU 程式庫本身就是 LLVM bitcode（各 runtime 自行加 -flto），不能做成
    # fat LTO 物件（NVPTX 需要 ptxas），所以不套用 MSVC 目標的 LTO 設定。
    set(${_p}_${t}_LLVM_ENABLE_LTO OFF CACHE STRING "" FORCE)
    set(${_p}_${t}_LLVM_ENABLE_FATLTO OFF CACHE BOOL "" FORCE)
    # CMake 先用 "-c --target=<t>" 辨識編譯器。NVPTX 的 -c 需要 -march 與
    # ptxas，這一步必定失敗，CMake 就改用不帶 --target 的編譯，也就是 clang
    # 的預設目標。Windows 主機的預設目標是 *-windows-msvc，CMake 因此把 clang
    # 當成 MSVC 相容（SIMULATE_ID=MSVC）：編譯指令不加 --target、libc++ 改用
    # /std:c++latest、C++ 標準功能清單為空。讓這個退回步驟看到 GNU 風格的
    # 目標；實際的每條編譯、連結指令都會在它後面再加上 --target=<t>。
    if(CMAKE_HOST_WIN32)
      foreach(_lang C CXX Fortran)
        set(${_p}_${t}_CMAKE_${_lang}_COMPILER_ARG1 "--target=x86_64-unknown-linux-gnu"
          CACHE STRING "Default target seen by CMake compiler identification" FORCE)
      endforeach()
      # 既有子建置會沿用 CMakeFiles/<ver>/CMake<LANG>Compiler.cmake 的辨識結果，
      # 新的 COMPILER_ARG1 不會讓 CMake 重新辨識。若舊結果是 MSVC 相容，就像上游
      # 的 <name>-clear 目標一樣刪掉這個子建置與其 stamp，讓它重新設定與建置。
      string(TOLOWER "${_p}" _name)
      set(_bins "${CMAKE_BINARY_DIR}/runtimes/${_name}-${t}-bins")
      file(GLOB _ids "${_bins}/CMakeFiles/*/CMakeCCompiler.cmake"
                     "${_bins}/CMakeFiles/*/CMakeCXXCompiler.cmake")
      foreach(_id IN LISTS _ids)
        file(STRINGS "${_id}" _msvc REGEX "_SIMULATE_ID \"MSVC\"")
        if(_msvc)
          message(STATUS "Clearing ${_name}-${t}: compiler was identified as MSVC compatible")
          file(REMOVE_RECURSE "${_bins}" "${CMAKE_BINARY_DIR}/runtimes/${_name}-${t}-stamps")
          break()
        endif()
      endforeach()
    endif()
  endforeach()
  # 舊版 build fix 在既有快取留下 GPU 專用設定（--target 旗標、-march 連結
  # 旗標、會掛上 nvptx_link.py 的檢查腳本）。子建置沿用自己的
  # CMakeCache.txt，只刪父快取的變數不會清掉子快取，所以這裡改以空值覆寫，
  # 經由 -D<var>= 傳進子建置。使用者自訂的其他值保持不變。
  foreach(_p BUILTINS RUNTIMES)
    foreach(_lang C CXX ASM)
      set(_key ${_p}_${t}_CMAKE_${_lang}_FLAGS)
      if(NOT DEFINED ${_key} OR "${${_key}}" MATCHES "^[ \t]*--target=[^ \t]+[ \t]*$")
        set(${_key} "" CACHE STRING "" FORCE)
      endif()
    endforeach()
  endforeach()
  set(_key RUNTIMES_${t}_CMAKE_EXE_LINKER_FLAGS)
  if(NOT DEFINED ${_key} OR "${${_key}}" MATCHES "^[ \t]*-march=sm_[0-9]+[a-z]?[ \t]*$")
    set(${_key} "" CACHE STRING "" FORCE)
  endif()
  # 空的 CMAKE_PROJECT_INCLUDE 在部分 CMake 版本會被當成目錄而報錯，
  # 改指向一個空檔案。
  set(_key RUNTIMES_${t}_CMAKE_PROJECT_INCLUDE)
  if(NOT DEFINED ${_key} OR "${${_key}}" MATCHES "portable-nvptx-check[.]cmake$")
    set(_noop "${CMAKE_BINARY_DIR}/portable-noop-project-include.cmake")
    if(NOT EXISTS "${_noop}")
      file(WRITE "${_noop}" "# Intentionally empty.\n")
    endif()
    set(${_key} "${_noop}" CACHE FILEPATH "" FORCE)
  endif()
  unset(_key)
  # libc 與 OpenMP 的 .bc 輸出被 CMake 當成執行檔；它們不是 ELF，安裝時
  # 不能讓 CMake 改寫 RPATH。
  set(RUNTIMES_${t}_CMAKE_BUILD_WITH_INSTALL_RPATH ON CACHE BOOL "")
endforeach()

if(PORTABLE_GPU_TARGETS)
  # libc 的標頭產生器 (libc/utils/hdrgen) 需要 PyYAML，並從腳本所在目錄 import
  # hdrgen 套件。在設定階段先檢查，避免建置數小時後才失敗。
  set(_py "${Python3_EXECUTABLE}")
  if(NOT _py)
    find_program(PORTABLE_PYTHON_FOR_CHECK NAMES python3 python)
    set(_py "${PORTABLE_PYTHON_FOR_CHECK}")
  endif()
  set(_chk "${CMAKE_BINARY_DIR}/portable-python-check")
  file(WRITE "${_chk}/portable_mod.py" "OK = 1\n")
  file(WRITE "${_chk}/check.py" "import portable_mod\nimport yaml\nprint('ok')\n")
  execute_process(COMMAND "${_py}" "${_chk}/check.py"
    RESULT_VARIABLE _py_res OUTPUT_VARIABLE _py_out ERROR_VARIABLE _py_err)
  if(NOT _py_res EQUAL 0)
    message(FATAL_ERROR
      "The GPU libc build needs a Python that can import PyYAML and modules next "
      "to the running script (Python3_EXECUTABLE=${_py}).\n${_py_err}\n"
      "Install PyYAML (python -m pip install pyyaml) or pass "
      "-DPython3_EXECUTABLE=<python with PyYAML>, or set -DPORTABLE_GPU_TARGETS= to "
      "skip the GPU targets.")
  endif()
endif()

unset(_PORTABLE_LAST_NVPTX_ARCH CACHE)

# FORCE：舊的建置目錄快取裡可能還留著 "default;x86_64-pc-windows-msvc"。
set(LLVM_RUNTIME_TARGETS "${_runtime_targets}" CACHE STRING "" FORCE)
set(LLVM_BUILTIN_TARGETS "${_builtin_targets}" CACHE STRING "" FORCE)

# /MT 靜態 libc++：每個 MSVC 目標多一個 "mt" multilib 子建置，安裝到
# lib/<triple>/mt/ 與 include/<triple>/mt/c++/v1/，並產生
# lib/<triple>/multilib.yaml，可用 -fmultilib-flag=mt 讓 clang 自動加入該目錄。
if(_mt_targets)
  set(LLVM_RUNTIME_MULTILIBS "mt" CACHE STRING "" FORCE)
  set(LLVM_RUNTIME_MULTILIB_mt_TARGETS "${_mt_targets}" CACHE STRING "" FORCE)
else()
  set(LLVM_RUNTIME_MULTILIBS "" CACHE STRING "" FORCE)
endif()
