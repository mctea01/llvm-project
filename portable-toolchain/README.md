# 可攜式 LLVM / MSVC PE/COFF 工具鏈

本目錄是 `custom-msvc-toolchain` 分支的建置與驗證腳本。原始碼修改都在同一分支的 commit 中。

## 原始碼修改摘要

| 範圍 | 檔案 | 行為 |
|---|---|---|
| 可攜 sysroot | `clang/lib/Driver/ToolChains/MSVC.cpp` | `<prefix>/sysroot/msvc` 存在且為 xwin winsysroot 版面時，視同隱含的 `/winsysroot`；忽略 `INCLUDE`/`LIB`；自動加入 `<prefix>/include` 與 `<prefix>/lib`；預設連結器為 `lld-link`。`--sysroot`、`/winsysroot`、`/vctoolsdir`、`/winsdkdir`、`-nostdinc`、`-nostdlib`、`-fuse-ld=` 皆優先 |
| 連結器風格 | 同上 | `-fuse-ld=ld.lld` 強制 GNU；`-fuse-ld=lld-link` 強制 MSVC；`-fuse-ld=lld` 或未指定時，`-Wl`/`-Xlinker`/`-z` 含 GNU ld 選項就改呼叫 `ld.lld -m <emu> --msvc-coff`，否則 `lld-link`。clang-cl 不會自動切換 |
| `as` 模式 | `clang/tools/driver/driver.cpp`、`clang/lib/Driver/ToolChain.cpp` | 以 `as` 或 `<triple>-as` 名稱執行 clang 時，行為同 GNU as（預設讀 stdin、輸出 a.out，轉換 `--64`、`--defsym`、`--gdwarf-N` 等） |
| COFF 組譯器 | `llvm/lib/MC/MCParser/COFFAsmParser.cpp` | 接受 `.type sym,@function`、`.size`、`.ident`、`.version`；MSVC 環境另接受 `.hidden` 等，`.rodata*` 對應 `.rdata[$x]`，`.text.x`/`.data.x`/`.bss.x` 對應 `$` 分組，ELF 旗標語法，忽略 `.note.GNU-stack`。MinGW 行為不變 |
| llvm-rc | `llvm/tools/llvm-rc/llvm-rc.cpp` | 偵測到 `-O`、`-J`、`-F`、`-o`、`--xxx` 等 GNU windres 專屬旗標時自動切換 windres 模式；預設目標為 MSVC 的工具鏈中，windres 預設改用 MSVC triple |
| llvm-ml | `llvm/lib/MC/MCParser/MasmParser.cpp`、`llvm/lib/Target/X86/AsmParser/X86AsmParser.cpp` | HLL 指令 `.IF`/`.ELSEIF`/`.ELSE`/`.ENDIF`、`.WHILE`/`.ENDW`、`.REPEAT`/`.UNTIL`/`.UNTILCXZ`、`.BREAK`/`.CONTINUE [.IF]`（支援 `&&`、`\|\|`、`!`、括號、`CARRY?` 等旗標；有 SBYTE/SWORD/SDWORD/SQWORD 型別時用有號比較）；字串函式 `@SubStr`/`@InStr`/`@SizeStr` 與 `CATSTR`/`SUBSTR`/`INSTR`/`SIZESTR`；`ASSUME reg:ptr type` 讓 `[reg].field` 解析欄位並推導 `[reg]` 寬度 |
| LLD | `lld/MinGW/Driver.cpp`、`lld/MinGW/Options.td` | 新增 `--msvc-coff`：不傳 `-lldmingw`（無 auto-import、pseudo relocation、全符號匯出）、`-shared` 自動產生同名 `.lib`、`-lfoo` 依序找 `foo.lib`、`libfoo.lib`、`libfoo.a`，找不到交給 lld-link 的 libpath；`--version-script`、`-soname` 警告後忽略 |
| Runtimes 建置 | `llvm/runtimes/CMakeLists.txt` | Windows 主機建置 OpenMP 時，runtimes 子建置相依剛建好的 `llvm-ml`（作為 ASM_MASM 組譯器） |

## MSVC 命令列工具

| MSVC 名稱 | 實作 | 說明 |
|---|---|---|
| `cl` / `link` / `lib` / `ml` / `ml64` / `rc` / `cvtres` / `mt` / `undname` | `clang-cl` / `lld-link` / `llvm-lib` / `llvm-ml` / `llvm-ml64` / `llvm-rc` / `llvm-cvtres` / `llvm-mt` / `llvm-undname` | 既有 LLVM 工具；`llvm-ml` 判斷 ml64 名稱改為不分大小寫 |
| `nmake` | `llvm-nmake`（新） | NMAKE 相容：巨集與取代、檔名巨集與 D/F/B/R 修飾、推論規則與搜尋路徑、批次規則 `::`、`!IF`/`!INCLUDE` 等前置處理與運算式、行內檔案 `<<`、`@ - -n !` 修飾字、`cd`/`set` 在同一描述區塊內生效、TOOLS.INI、MAKEFLAGS、`/A /B /C /D /E /F /G /I /K /N /P /Q /R /S /T /U /X /Y`；額外的 `/J [N]` 平行建置，每個目標的輸出整段印出，批次規則依工作數拆分 |
| `dumpbin` | `llvm-dumpbin`（新） | `/HEADERS /EXPORTS /IMPORTS[:dll] /DEPENDENTS /SYMBOLS /RELOCATIONS /RAWDATA /DISASM /DIRECTIVES /SECTION /LINKERMEMBER /ARCHIVEMEMBERS /LOADCONFIG /TLS /CLRHEADER /PDBPATH /ALL /OUT /SUMMARY`，輸出版面比照原版 |
| `editbin` | `llvm-editbin`（新） | `/SUBSYSTEM /STACK /HEAP /LARGEADDRESSAWARE /DYNAMICBASE /NXCOMPAT /HIGHENTROPYVA /TSAWARE /APPCONTAINER /INTEGRITYCHECK /GUARD /ALLOWBIND /ALLOWISOLATION /OSVERSION /VERSION /SWAPRUN /SECTION /RELEASE`；`/BIND`、`/REBASE` 不支援 |

post-install 會在 `bin` 以 hardlink 建立上述 MSVC 名稱，全部指向 `llvm-msvc-shim`。轉接程式依自己的名稱決定要執行哪個工具：

- 預設（`LLVM_MSVC_TOOLS=auto`）：在 Visual Studio 開發環境中（vcvars 設了 `VCToolsInstallDir`，且 `VCToolsInstallDir\bin\Host<host>\<target>` 有同名工具）執行 Microsoft 原版，否則執行旁邊的 LLVM 工具。
- `LLVM_MSVC_TOOLS=llvm` 一律用 LLVM 工具；`LLVM_MSVC_TOOLS=msvc` 一律用原版（找不到時從 PATH 搜尋，跳過工具鏈自己的 bin，仍找不到則失敗）。
- `LLVM_MSVC_SHIM_VERBOSE=1` 會在 stderr 印出實際執行的程式。

參數（Windows 上為原始命令列）、標準輸入輸出與結束碼都原封不動傳遞。Microsoft 原版工具不隨工具鏈散布。

## 使用流程（Windows）

1. 每位使用者自行取得 [xwin](https://github.com/Jake-Shadle/xwin/releases) 並接受 Microsoft 授權後建立 sysroot（工具鏈不散布 CRT/SDK）。建置 runtimes 時也會用到這個 sysroot，所以要在建置**之前**完成，並包含所有要建置 runtimes 的架構：
   ```
   pwsh -File llvm-project/portable-toolchain/setup-sysroot.ps1 -Prefix D:\Toolchain -AcceptLicense -Arch x64,x86,arm64
   ```
   `-Arch` 預設為主機架構，可接受 x86_64/x64、x86/i686、aarch64/arm64、aarch/arm 或 all；之後再加入其他架構時，會保留先前已安裝的架構。
2. GPU 目標的 libc 需要能 `import yaml` 的 Python（`python -m pip install pyyaml`），設定階段會先檢查。
3. 建置與安裝（建議使用新的建置目錄，runtimes 的目錄配置已改變）：
   ```
   cmake -B build -S llvm-project/llvm -G Ninja -C llvm-project/portable-toolchain/build_llvm_full.cmake
   ninja -C build install
   pwsh -File llvm-project/portable-toolchain/post-install.ps1 -Prefix D:\Toolchain -DepDir D:\source\LLVM
   ```
   post-install 會把 `-DepDir` 的預編譯依賴庫（DLL、標頭、程式庫、Python 標準庫等）合併進 `bin`/`include`/`lib`/`share`，不覆蓋 LLVM 自身的檔案；加 `-SkipDeps` 可略過。
4. 驗證：
   ```
   pwsh -File verify-stage1.ps1 -Prefix D:\Toolchain
   pwsh -File verify-stage2.ps1 -Prefix D:\Toolchain [-ZlibNgSrc D:\src\zlib-ng]
   pwsh -File verify-runtimes.ps1 -Prefix D:\Toolchain
   ```

腳本皆以 UTF-8 輸出，可在 PowerShell 7 或 Windows PowerShell 5.1 執行。

## Builtins 與 runtimes（`runtimes_targets.cmake`）

| 目標 | 內容 |
|---|---|
| `x86_64-pc-windows-msvc` | builtins、compiler-rt（ASan、UBSan、profile、fuzzer 等）、libc++、OpenMP、flang-rt |
| `aarch64-pc-windows-msvc` | builtins、compiler-rt、libc++、OpenMP、flang-rt（上游 ASan 在 Windows 只支援 x86，會自動略過） |
| `i686-pc-windows-msvc` | builtins、compiler-rt、libc++、OpenMP（flang 不支援 32 位元 Windows） |
| `arm64ec-pc-windows-msvc` | 只有 builtins：xwin 不提供 ARM64EC 的 CRT，其他 runtimes 無法連結 |
| `amdgcn-amd-amdhsa` | builtins、compiler-rt（profile、ubsan_minimal）、LLVM libc、libc++/libc++abi、OpenMP 裝置端程式庫、libclc、flang-rt |
| `nvptx64-nvidia-cuda` | builtins、compiler-rt（profile）、LLVM libc、libc++/libc++abi、OpenMP 裝置端程式庫、libclc、flang-rt |

- `armv7`/`thumbv7-pc-windows-msvc` 不在清單中：compiler-rt 的 builtins 對 MSVC ARM32 沒有原始碼清單，Windows SDK 10.0.26100 起也不提供 ARM32 程式庫。
- MSVC 目標以剛建好的 clang-cl/lld-link 加上 `/winsysroot <sysroot>` 建置，不需要 Visual Studio 開發者命令列；OpenMP 的 MASM 檔改用剛建好的 `llvm-ml`。
- 可用 `-DPORTABLE_MSVC_TARGETS=...`、`-DPORTABLE_GPU_TARGETS=...`（空字串為關閉）、`-DPORTABLE_GPU_FLANG_RT=OFF`、`-DPORTABLE_MSVC_SYSROOT=<dir>` 調整。這些 `-D` 必須寫在 `-C build_llvm_full.cmake` **之前**，cmake 依序處理參數，寫在後面時快取腳本已用預設值算完。
- 安裝配置一律分目標目錄（`LLVM_ENABLE_PER_TARGET_RUNTIME_DIR=ON`）：
  - compiler-rt：`lib\clang\<ver>\lib\<triple>\clang_rt.*.lib`（含 ASan DLL）。clang 依 `--target` 的完整 triple 找這個目錄，指定其他架構時請寫成 `--target=aarch64-pc-windows-msvc` 這種含 `pc` 的形式；`-rtlib=compiler-rt` 會連結 `clang_rt.builtins.lib`。
  - libc++、OpenMP 的 import library 與 GPU 程式庫：`lib\<triple>\`；`-fopenmp` 與 `-l` 會自動搜尋。
  - DLL：x86_64 的 `libomp.dll`、`c++.dll` 在 `bin\`，其他架構在 `bin\<triple>\`。
  - libc++ 標頭：`include\c++\v1` 與各目標的 `include\<triple>\c++\v1`（`__config_site`）。MSVC 與直接編譯 GPU 目標時，clang 不會自動加入，需自行寫 `-nostdinc++ -isystem <prefix>\include\<triple>\c++\v1 -isystem <prefix>\include\c++\v1`。GPU 的 LLVM libc 標頭在 `include\<triple>\`，會自動加入。
- GPU 目標的子建置以 `CMAKE_SYSTEM_NAME=Linux` 設定，產出與上游相同的 `.a`/`.o` 檔名。NVPTX 連結成可執行檔需要 CUDA 的 `nvlink`/`ptxas`（`sysroot\cuda`），編譯成 bitcode 則不需要。上游 offload 在 Windows 只有 Level Zero 外掛，沒有 CUDA/AMDGPU 外掛，因此 Windows 主機上無法直接執行 OpenMP offload 程式；裝置端程式庫仍可用於 HIP/CUDA 與交叉編譯。
