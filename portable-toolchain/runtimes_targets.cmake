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
#   -DPORTABLE_NVPTX_LINK_ARCH=sm_75                (僅 NVPTX runtime 的執行檔連結)
#   -DPORTABLE_NVPTX_LINK_ARCH:STRING=             (不額外指定連結架構)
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

set(PORTABLE_NVPTX_LINK_ARCH "sm_75" CACHE STRING
  "NVPTX runtime executable link architecture, e.g. sm_75 (empty for driver default)")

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
    if(NOT "${PORTABLE_NVPTX_LINK_ARCH}" STREQUAL "" AND
       NOT PORTABLE_NVPTX_LINK_ARCH MATCHES "^sm_[0-9]+[a-z]?$")
      message(FATAL_ERROR "Expected an NVPTX architecture such as sm_75, or an empty string.")
    endif()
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

    # Windows 主機上，即使 CMake 知道目標三元組，產生的 Clang 指令仍可能
    # 缺少 --target。只對 GPU 子專案補上參數，保留既有的自訂選項。
    foreach(_lang C CXX ASM)
      set(_gpu_key "${_p}_${t}_CMAKE_${_lang}_FLAGS")
      set(_gpu_flags "${${_gpu_key}}")
      # 舊 repair_nvptx.cmake 把 sm_89 寫入 C / CXX 快取，與 +ptx63 衝突。
      # 只移除該舊值，不更動其他架構、主機或 AMDGPU 的旗標。
      if(_cache_name STREQUAL "NVPTX" AND _p STREQUAL "RUNTIMES" AND
         NOT _lang STREQUAL "ASM")
        while(_gpu_flags MATCHES "(^|[ \t])-march=sm_89([ \t]|$)")
          string(REGEX REPLACE "(^|[ \t])-march=sm_89([ \t]|$)" " " _gpu_flags "${_gpu_flags}")
          string(STRIP "${_gpu_flags}" _gpu_flags)
          message(STATUS "Removed legacy -march=sm_89 from ${_gpu_key}")
        endwhile()
      endif()
      string(REGEX MATCHALL "(^|[ \t])--?target(=|[ \t]+)[^ \t]+" _targets "${_gpu_flags}")
      foreach(_target IN LISTS _targets)
        if(NOT _target MATCHES "(=|[ \t])${t}$")
          message(FATAL_ERROR "Conflicting target in ${_gpu_key}: ${_gpu_flags} (expected ${t})")
        endif()
      endforeach()
      if(NOT _targets)
        string(STRIP "${_gpu_flags} --target=${t}" _gpu_flags)
      endif()
      set(${_gpu_key} "${_gpu_flags}" CACHE STRING "Clang flags for ${t} (${_p}, ${_lang})" FORCE)
    endforeach()
    unset(_gpu_key)
    unset(_gpu_flags)
  endforeach()

  if(_cache_name STREQUAL "NVPTX")
    set(RUNTIMES_${t}_CMAKE_BUILD_WITH_INSTALL_RPATH ON CACHE BOOL "")
    # CMake 將 libm.bc 視為 executable。只改連結步驟，保留通用的 GPU 物件。
    set(_key "RUNTIMES_${t}_CMAKE_EXE_LINKER_FLAGS")
    set(_link "${${_key}}")
    if(_PORTABLE_LAST_NVPTX_ARCH)
      string(REGEX REPLACE "(^|[ \t])-march=${_PORTABLE_LAST_NVPTX_ARCH}([ \t]|$)"
        " " _link "${_link}")
    endif()
    string(STRIP "${_link}" _link)
    set(_added "")
    if(PORTABLE_NVPTX_LINK_ARCH)
      if(_link MATCHES "(^|[ \t])-march=([^ \t]+)")
        if(NOT "${CMAKE_MATCH_2}" STREQUAL "${PORTABLE_NVPTX_LINK_ARCH}")
          message(FATAL_ERROR "Conflicting -march in ${_key}: ${_link}")
        endif()
      else()
        set(_added "${PORTABLE_NVPTX_LINK_ARCH}")
        string(APPEND _link " -march=${_added}")
      endif()
    endif()
    string(STRIP "${_link}" _link)
    set(${_key} "${_link}" CACHE STRING "NVPTX runtime executable link flags" FORCE)
    set(_PORTABLE_LAST_NVPTX_ARCH "${_added}" CACHE INTERNAL "Managed NVPTX link flag")
    message(STATUS "NVPTX runtime CXX flags: ${RUNTIMES_${t}_CMAKE_CXX_FLAGS}")
    message(STATUS "NVPTX runtime executable link flags: ${_link}")

    # 只在 NVPTX runtime 子專案檢查實際收到的參數，避免在主機上試跑 GPU 程式。
    set(_nvptx_launcher "${CMAKE_CURRENT_LIST_DIR}/nvptx_link.py")
    if(NOT EXISTS "${_nvptx_launcher}")
      message(FATAL_ERROR "Missing ${_nvptx_launcher}. Extract the complete portable-toolchain folder.")
    endif()
    set(_nvptx_python "${Python3_EXECUTABLE}")
    if(NOT _nvptx_python)
      find_program(_nvptx_python_bin NAMES python3 python REQUIRED)
      set(_nvptx_python "${_nvptx_python_bin}")
    endif()
    set(_check "${CMAKE_BINARY_DIR}/portable-nvptx-check.cmake")
    set(_hook "RUNTIMES_${t}_CMAKE_PROJECT_INCLUDE")
    if("${${_hook}}" STREQUAL "" OR "${${_hook}}" STREQUAL "${_check}")
      file(CONFIGURE OUTPUT "${_check}" CONTENT [=[
if(CMAKE_SOURCE_DIR STREQUAL CMAKE_CURRENT_SOURCE_DIR AND CMAKE_CXX_COMPILER_LOADED)
  foreach(_lang C CXX)
    if(CMAKE_${_lang}_FLAGS MATCHES "(^|[ \t])-march=sm_89([ \t]|$)")
      message(FATAL_ERROR "Stale -march=sm_89 found in CMAKE_${_lang}_FLAGS. Reload the portable cache with -C.")
    endif()
    if(NOT CMAKE_${_lang}_FLAGS MATCHES "(^|[ \t])--?target(=|[ \t]+)@t@([ \t]|$)")
      message(FATAL_ERROR "Missing --target=@t@ in NVPTX CMAKE_${_lang}_FLAGS. Check the parent runtime cache.")
    endif()
  endforeach()
  if(NOT "@PORTABLE_NVPTX_LINK_ARCH@" STREQUAL "" AND
     NOT CMAKE_EXE_LINKER_FLAGS MATCHES "(^|[ \t])-march=@PORTABLE_NVPTX_LINK_ARCH@([ \t]|$)")
    message(FATAL_ERROR "Missing -march=@PORTABLE_NVPTX_LINK_ARCH@ in NVPTX CMAKE_EXE_LINKER_FLAGS.")
  endif()
  # Flang-RT 在建立目標時就會檢查 cxx_std_17，不能等到 DEFER。
  # 只在功能清單為空時探測，沿用子專案的編譯旗標，不加入連結用的 -march。
  if(CMAKE_CXX_COMPILER_TARGET STREQUAL "@t@" AND
     CMAKE_CXX_COMPILER_ID STREQUAL "Clang" AND
     "flang-rt" IN_LIST LLVM_ENABLE_RUNTIMES AND NOT CMAKE_CXX_COMPILE_FEATURES)
    set(_probe "${CMAKE_CURRENT_BINARY_DIR}/CMakeFiles/portable-nvptx-cxx17.cpp")
    file(WRITE "${_probe}" [==[
#ifndef __NVPTX__
#error Expected an NVPTX target
#endif
static_assert(__cplusplus >= 201703L);
template<class T> constexpr int test() {
  if constexpr (sizeof(T) > 1) return 1;
  return 0;
}
static_assert(test<int>() == 1);
]==])
    separate_arguments(_args NATIVE_COMMAND "${CMAKE_CXX_COMPILER_ARG1} ${CMAKE_CXX_FLAGS}")
    execute_process(
      COMMAND "${CMAKE_CXX_COMPILER}" ${_args} -nogpulib -std=c++17 -fsyntax-only "${_probe}"
      RESULT_VARIABLE _rc ERROR_VARIABLE _err)
    file(REMOVE "${_probe}")
    if(NOT "${_rc}" STREQUAL "0")
      message(FATAL_ERROR "NVPTX C++17 probe failed (${_rc}): ${_err}")
    endif()
    set(CMAKE_CXX17_STANDARD_COMPILE_OPTION "-std=c++17")
    set(CMAKE_CXX17_EXTENSION_COMPILE_OPTION "-std=gnu++17")
    list(APPEND CMAKE_CXX17_COMPILE_FEATURES cxx_std_17)
    set(CMAKE_CXX_COMPILE_FEATURES cxx_std_17)
    message(STATUS "NVPTX: verified C++17 for flang-rt (empty CMake feature list)")
    unset(_probe)
    unset(_args)
    unset(_rc)
    unset(_err)
  endif()

  # On Windows libc++ can infer clang-cl from CMAKE_CXX_SIMULATE_ID even
  # though the NVPTX sub-build uses clang++. Replace the exact private
  # option after libc++ has created its targets. Leave the host ABI alone.
  function(portable_fix_nvptx_libcxx)
    foreach(_target cxx_static cxx_shared cxx_experimental)
      if(NOT TARGET "${_target}")
        continue()
      endif()
      get_target_property(_opts "${_target}" COMPILE_OPTIONS)
      if("/std:c++latest" IN_LIST _opts)
        list(TRANSFORM _opts REPLACE "^/std:c[+][+]latest$" "-std=c++26")
        set_property(TARGET "${_target}" PROPERTY COMPILE_OPTIONS "${_opts}")
        message(STATUS "NVPTX ${_target}: replaced /std:c++latest with -std=c++26")
      endif()
    endforeach()
  endfunction()
  cmake_language(DEFER CALL portable_fix_nvptx_libcxx)
  function(portable_setup_nvptx_links)
    foreach(_name libmbitcode libcbitcode)
      if(TARGET "${_name}")
        get_target_property(_type "${_name}" TYPE)
        if(_type STREQUAL "EXECUTABLE")
          set_property(TARGET "${_name}" PROPERTY CXX_LINKER_LAUNCHER
            "@_nvptx_python@;@_nvptx_launcher@")
          set_property(TARGET "${_name}" APPEND PROPERTY LINK_DEPENDS "@_nvptx_launcher@")
          message(STATUS "Enabled NVPTX response file retry for ${_name}")
        endif()
      endif()
    endforeach()
  endfunction()
  cmake_language(DEFER CALL portable_setup_nvptx_links)
  message(STATUS "Verified NVPTX runtime compiler and linker flags")
endif()
]=] @ONLY)
      set(${_hook} "${_check}" CACHE FILEPATH "Check NVPTX runtime flags" FORCE)
    else()
      message(STATUS "Keeping user CMAKE_PROJECT_INCLUDE for ${t}. Skipping NVPTX flag check.")
    endif()
  endif()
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
