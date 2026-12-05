# build_llvm_full.cmake
# 執行方式（在 D:\source 下，使用既有的 clang-cl / lld-link 與 ninja）:
#   cmake -B build -S llvm-project/llvm -G Ninja -C llvm-project/portable-toolchain/build_llvm_full.cmake
#   ninja -C build install
#   pwsh -File llvm-project/portable-toolchain/post-install.ps1 -Prefix D:/Toolchain

set(CMAKE_INSTALL_PREFIX "D:/Toolchain" CACHE PATH "")
set(CMAKE_BUILD_TYPE "Release" CACHE STRING "")

# 宿主編譯器：用 clang-cl + lld-link 建置，ThinLTO 才能運作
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
set(LLVM_PARALLEL_LINK_JOBS "4" CACHE STRING "")

# 7. 依賴庫
set(DEP_DIR "D:/source/LLVM")

set(LLVM_ENABLE_LZMA "FORCE_ON" CACHE STRING "")
set(LIBLZMA_INCLUDE_DIR "${DEP_DIR}/include" CACHE PATH "")
set(LIBLZMA_LIBRARY "${DEP_DIR}/lib/lzma.lib" CACHE FILEPATH "")

set(MSVC_DIA_SDK_DIR "C:/Program Files/Microsoft Visual Studio/2022/Community/DIA SDK/" CACHE STRING "")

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
set(Python3_ROOT_DIR "${DEP_DIR}" CACHE PATH "")
set(Python3_INCLUDE_DIR "${DEP_DIR}/include/python3.14" CACHE PATH "")
set(Python3_LIBRARY "${DEP_DIR}/lib/python314.lib" CACHE FILEPATH "")
# 建置期間的腳本 (libc++ 的 generate_iwyu_mapping.py、OpenMP 的
# message-converter.py 等) 會 import 與腳本同目錄的模組。若這個 python.exe
# 旁有 python3XX._pth (embeddable 版的作法) 或設定了 PYTHONSAFEPATH，
# 腳本目錄不會加入 sys.path 而失敗。這種情況請改用一般安裝的 Python 3.14：
#   cmake ... -DPython3_EXECUTABLE=C:/Python314/python.exe
set(Python3_EXECUTABLE "${DEP_DIR}/bin/python.exe" CACHE FILEPATH "")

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

# 10. 各 MSVC / GPU 目標的 builtins 與 runtimes
include("${CMAKE_CURRENT_LIST_DIR}/runtimes_targets.cmake")
