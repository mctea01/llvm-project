# runtimes_targets.cmake
# 由 build_llvm_full.cmake 在檔尾 include。為每個支援的 MSVC 目標與 GPU 目標
# 設定 compiler-rt builtins 與 LLVM runtimes。
#
# 可在 cmake 命令列覆寫（-D 要寫在 -C build_llvm_full.cmake 之前）：
#   -DPORTABLE_MSVC_SYSROOT=<xwin winsysroot 目錄>  (預設 <安裝前綴>/sysroot/msvc)
#   -DPORTABLE_MSVC_TARGETS="x86_64-pc-windows-msvc;..."
#   -DPORTABLE_GPU_TARGETS="amdgcn-amd-amdhsa;nvptx64-nvidia-cuda"  (設為空字串可關閉 GPU)
#   -DPORTABLE_GPU_FLANG_RT=OFF                      (GPU 不建置 flang-rt)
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

set(PORTABLE_MSVC_SYSROOT "${CMAKE_INSTALL_PREFIX}/sysroot/msvc" CACHE PATH
  "xwin winsysroot used to build the MSVC runtimes (empty: use INCLUDE/LIB of the host environment)")
set(PORTABLE_MSVC_TARGETS
  "x86_64-pc-windows-msvc;i686-pc-windows-msvc;aarch64-pc-windows-msvc;arm64ec-pc-windows-msvc"
  CACHE STRING "MSVC targets to build builtins/runtimes for")
set(PORTABLE_GPU_TARGETS "amdgcn-amd-amdhsa;nvptx64-nvidia-cuda" CACHE STRING
  "GPU targets to build builtins/runtimes for")
option(PORTABLE_GPU_FLANG_RT "Build flang-rt for the GPU targets" ON)

# 多個 MSVC 目標的 libc++/OpenMP 會安裝同名檔案，必須分目錄
# (lib/<triple>/、include/<triple>/、lib/clang/<ver>/lib/<triple>/)。
# Windows 主機的預設值是 OFF，這裡強制開啟。
set(LLVM_ENABLE_PER_TARGET_RUNTIME_DIR ON CACHE BOOL "" FORCE)

set(_runtime_targets "")
set(_builtin_targets "")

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
  if(_rt)
    list(APPEND _runtime_targets ${t})
    set(RUNTIMES_${t}_LLVM_ENABLE_RUNTIMES "${_rt}" CACHE STRING "")
    # libomp.dll 與 c++.dll 預設裝到 bin/，各架構同名會互相覆蓋。主機架構
    # (x86_64) 保留在 bin/，其他架構改裝到 bin/<triple>/；import library 本來
    # 就在 lib/<triple>/。
    if(NOT t MATCHES "^x86_64-")
      set(RUNTIMES_${t}_CMAKE_INSTALL_BINDIR "bin/${t}" CACHE STRING "")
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
  # The GPU sub-builds use the GNU style clang driver and produce ELF/bitcode
  # archives (libc.a, libompdevice.a, ...). Without this, CMake on a Windows
  # host would pick the Windows platform rules (.lib/.obj names, MSVC runtime
  # flags) that the GPU toolchains do not look for. Linux is the platform these
  # builds are developed and tested with upstream.
  foreach(_p BUILTINS RUNTIMES)
    set(${_p}_${t}_CMAKE_SYSTEM_NAME Linux CACHE STRING "")
  endforeach()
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

# FORCE：舊的建置目錄快取裡可能還留著 "default;x86_64-pc-windows-msvc"。
set(LLVM_RUNTIME_TARGETS "${_runtime_targets}" CACHE STRING "" FORCE)
set(LLVM_BUILTIN_TARGETS "${_builtin_targets}" CACHE STRING "" FORCE)
