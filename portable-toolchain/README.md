# 可攜式 LLVM / MSVC PE/COFF 工具鏈

本目錄是 `custom-msvc-toolchain` 分支的建置與驗證腳本。原始碼修改都在同一分支的 commit 中。

## 原始碼修改摘要

| 範圍 | 檔案 | 行為 |
|---|---|---|
| 可攜 sysroot | `clang/lib/Driver/ToolChains/MSVC.cpp` | `<prefix>/sysroot/msvc` 存在且為 xwin winsysroot 版面時，視同隱含的 `/winsysroot`；`INCLUDE`/`EXTERNAL_INCLUDE`/`LIB` 任一有設定（非空）時只用這些環境變數、不使用 sysroot，避免混用兩套 CRT/SDK（預設連結器仍是 `lld-link`）；自動加入 `<prefix>/include` 與 `<prefix>/lib`；預設連結器為 `lld-link`。`--sysroot`、`/winsysroot`、`/vctoolsdir`、`/winsdkdir`、`-nostdinc`、`-nostdlib`、`-fuse-ld=` 皆優先 |
| sysroot 備援 | `clang/lib/Driver/Driver.cpp`、`ToolChains/MSVC.cpp`、`ToolChains/MinGW.cpp` | 隱含的 MSVC 目標（預設 triple，或未寫環境的 `--target`，例如 `x86_64-pc-windows`）若有設定 `INCLUDE`/`EXTERNAL_INCLUDE`/`LIB`，直接維持 MSVC，不做任何安裝偵測；否則依序嘗試：1. `<prefix>/sysroot/msvc`；2. 系統 MSVC（vcvars 環境、VS 安裝程式、登錄檔）；3. `<prefix>/sysroot/mingw`（llvm-mingw 或 mingw-w64 目錄，視同 `--sysroot`）；4. 系統 MinGW（clang 旁的 `<arch>-w64-mingw32`，或 PATH 上的 `<arch>-w64-mingw32-gcc`）。3、4 會把目標改成 `<arch>-w64-windows-gnu`；有 gcc 時預設 libgcc/libstdc++，否則 compiler-rt/libc++/libunwind，compiler-rt 找不到時改用 sysroot 內 `lib/clang/<版本>/lib/windows` 的版本。都找不到時維持 MSVC。寫明 `-msvc` 的 `--target`、clang-cl、`as` 模式、`--sysroot`、`/winsysroot`、`/vctoolsdir`、`/winsdkdir`、`-fuse-ld=lld-link`/`link`/`ld.lld`/`bfd` 不套用備援 |
| 連結器風格 | 同上 | `-fuse-ld=ld.lld` 強制 GNU；`-fuse-ld=lld-link` 強制 MSVC；`-fuse-ld=lld` 或未指定時，`-Wl`/`-Xlinker`/`-z` 含 GNU ld 選項就改呼叫 `ld.lld -m <emu> --msvc-coff`，否則 `lld-link`。clang-cl 不會自動切換 |
| `as` 模式 | `clang/tools/driver/driver.cpp`、`clang/lib/Driver/ToolChain.cpp` | 以 `as` 或 `<triple>-as` 名稱執行 clang 時，行為同 GNU as（預設讀 stdin、輸出 a.out，轉換 `--64`、`--defsym`、`--gdwarf-N` 等） |
| COFF 組譯器 | `llvm/lib/MC/MCParser/COFFAsmParser.cpp` | 接受 `.type sym,@function`、`.size`、`.ident`、`.version`；MSVC 環境另接受 `.hidden` 等，`.rodata*` 對應 `.rdata[$x]`，`.text.x`/`.data.x`/`.bss.x` 對應 `$` 分組，ELF 旗標語法，忽略 `.note.GNU-stack`。MinGW 行為不變 |
| llvm-rc | `llvm/tools/llvm-rc/llvm-rc.cpp` | 偵測到 `-O`、`-J`、`-F`、`-o`、`--xxx` 等 GNU windres 專屬旗標時自動切換 windres 模式；預設目標為 MSVC 的工具鏈中，windres 預設改用 MSVC triple |
| llvm-ml | `llvm/lib/MC/MCParser/MasmParser.cpp`、`llvm/lib/Target/X86/AsmParser/X86AsmParser.cpp` | HLL 指令 `.IF`/`.ELSEIF`/`.ELSE`/`.ENDIF`、`.WHILE`/`.ENDW`、`.REPEAT`/`.UNTIL`/`.UNTILCXZ`、`.BREAK`/`.CONTINUE [.IF]`（支援 `&&`、`\|\|`、`!`、括號、`CARRY?` 等旗標；有 SBYTE/SWORD/SDWORD/SQWORD 型別時用有號比較）；字串函式 `@SubStr`/`@InStr`/`@SizeStr` 與 `CATSTR`/`SUBSTR`/`INSTR`/`SIZESTR`；`ASSUME reg:ptr type` 讓 `[reg].field` 解析欄位並推導 `[reg]` 寬度 |
| LLD | `lld/MinGW/Driver.cpp`、`lld/MinGW/Options.td` | 新增 `--msvc-coff`：不傳 `-lldmingw`（無 auto-import、pseudo relocation、全符號匯出）、`-shared` 自動產生同名 `.lib`、`-lfoo` 依序找 `foo.lib`、`libfoo.lib`、`libfoo.a`，找不到交給 lld-link 的 libpath；`-soname` 警告後忽略；DLL 匯出見下方「DLL 匯出」；未給 `-m` 時依第一個輸入物件推導機器類型（也不再需要 `-m` 才進 PE 模式）；`--sysroot=<dir>` 轉為 `/winsysroot:<dir>` |
| lld-link 可攜 sysroot | `lld/COFF/Driver.cpp` | 直接執行 lld-link（含 `link` 別名、`ld.lld --msvc-coff`）時，`<安裝目錄>/sysroot/msvc` 視同隱含的 `/winsysroot`，依物件的機器類型選 `lib/<架構>`；有設定 `LIB` 時只用 `LIB`、不加 sysroot（與上游相同）；`/lldignoreenv` 不讀 `LIB`，此時仍用 sysroot；另搜尋 `lib/clang/<ver>/lib/<triple>` 與 `lib/<triple>`。`/winsysroot`、`/vctoolsdir`、`/winsdkdir`、`/portablesysroot:no` 優先；MinGW 模式不受影響。clang 會自行傳入路徑並加 `-portablesysroot:no` |
| Fat LTO | `lld/CMakeLists.txt`、`lld/COFF/Driver.cpp`、`lld/MinGW/Driver.cpp`、`clang/lib/Driver/ToolChains/MSVC.cpp` | 建置選項 `LLD_DEFAULT_FAT_LTO_OBJECTS=ON`（本設定已開啟）讓 lld-link 與 `ld.lld --msvc-coff` 預設使用 fat LTO 物件中的 bitcode；單次關閉用 `/fat-lto-objects:no`、`--no-fat-lto-objects` 或 clang 連結時的 `-fno-fat-lto-objects`。lld-link 收到 `/LTCG`（`/LTCG:OFF` 除外）也會使用 bitcode。未明確指定 `/fat-lto-objects` 時，bitcode 無法使用（例如其他 LLVM 版本產生、或目標不受支援）的物件會發出警告並改用其原生碼；明確指定時維持錯誤。clang 連結時的 `-ffat-lto-objects`/`-fno-fat-lto-objects` 會轉送給連結器。MinGW 模式維持上游預設（關閉） |
| MSVC 目標的連結輸入 | `clang/lib/Driver/Driver.cpp` | `clang main.c setargv.obj ole32.lib` 這類不在目前目錄、沒有路徑的 `.obj`/`.lib` 交給連結器從程式庫路徑尋找（與 clang-cl、link.exe 相同），不再報 no such file |
| Runtimes 建置 | `llvm/runtimes/CMakeLists.txt` | Windows 主機建置 OpenMP 時，runtimes 子建置相依剛建好的 `llvm-ml`（作為 ASM_MASM 組譯器） |
| ASan CRT | `clang/lib/Driver/ToolChains/MSVC.cpp`、`clang/lib/Driver/SanitizerArgs.cpp` | ASan thunk 依最後一個 `/MD`/`/MT`（含 d）選擇，`-fms-runtime-lib=` 優先；`-fms-runtime-lib=static_dbg`/`dll_dbg` 與 `/MTd`/`/MDd` 一樣報錯 |
| GNUstep sysroot | `clang/lib/Driver/ToolChains/GNUstep.cpp`、`ToolChains/Clang.cpp`、`ToolChains/Gnu.cpp`、`ToolChains/MinGW.cpp`、`ToolChains/MSVC.cpp`、`clang/include/clang/Options/Options.td` | `<prefix>/sysroot/gnustep` 有目前目標的 libobjc 時，Objective-C 預設改用 GNUstep 2.2 執行期（非 Darwin 上游預設為 fragile 的 GCC 執行期）、開啟 blocks、定義 `gnustep-config --objc-flags` 的巨集、加入標頭與程式庫目錄，連結含 Objective-C 原始檔（或 `-fobjc-link-runtime`）時自動連結 gnustep-base 與 libobjc。新增 `-static-libobjc`、`-no-gnustep-sysroot`。詳見下方「Objective-C 與 GNUstep」 |
| GNUstep 2 ivar 位移 | `clang/lib/CodeGen/CGObjCGNU.cpp` | 上游錯誤修正：子類別的 ivar 放在父類別尾端的 padding 時（例如父類別最後是 `char`），GNUstep 2 ABI 的 ivar 位移為負值，上游以無號數建立常數，開啟 assertion 的 clang 會當掉（編譯 gnustep-base 的 `GSMime.m` 時發生）；未開 assertion 的輸出不變 |
| PGO 建置 | `llvm/cmake/modules/HandleLLVMOptions.cmake` | 以 clang-cl + lld-link 且開啟 LTO 建置時，`LLVM_BUILD_INSTRUMENTED=CSIR` 會把 `/lto-cs-profile-generate /lto-cs-profile-file:` 傳給 lld-link，`LLVM_PROFDATA_FILE` 會加上 `/lto-cs-profile-file:`（clang 驅動程式在 ELF 上本來就會傳，直接呼叫 lld-link 時缺少，導致 CS-PGO 的插樁與使用都不會發生）。不含情境敏感資料的設定檔在 LTO 後端會被略過 |

## DLL 匯出（`ld.lld --msvc-coff`）

MSVC 模式預設與 link.exe 相同，只匯出 `__declspec(dllexport)`、`.def` 與 `/export` 指定的符號，不會像 MinGW 自動匯出全部。需要時可用以下選項，全部由連結器處理，不依賴 MinGW 執行期：

| 選項 | 效果 |
|---|---|
| `--export-all-symbols` | 匯出所有已定義的外部符號。排除 CRT、C++ 標準庫、compiler-rt 等靜態庫（libcmt、msvcrt、libvcruntime、libucrt、libcpmt、clang_rt.* 等），也排除 `DllMain`、MSVC 的常數 COMDAT（`??_C@`、`__real@`、`__xmm@`）與 RTTI/EH 資料。資料符號自動標成 DATA |
| `--exclude-libs=a.lib,b.lib` 或 `ALL` | 指定靜態庫中的符號不自動匯出 |
| `--exclude-symbols=a,b` | 指定符號不自動匯出 |
| `--version-script=file` | `global:` 的名稱與萬用字元轉為匯出，`extern "C++"` 內的樣式比對去除回傳型別的反修飾名稱（如 `ns::*`、`ns::f(int)`）。`local:` 的確切名稱排除於 `--export-all-symbols` 之外。版本標籤沒有 PE 對應，會忽略 |
| `--out-def=file` | 輸出實際匯出的 `.def` |

i386 的樣式比對不含前置底線與 stdcall 的 `@N`，實際匯出名稱則與 dllexport 相同。直接使用 lld-link 時可用對應的 `-export-all-symbols`、`-exclude-libs:`、`-exportglob:`、`-exportglobcxx:`。LTO（bitcode）輸入同樣適用。

## MSVC 命令列工具

| MSVC 名稱 | 實作 | 說明 |
|---|---|---|
| `cl` / `link` / `lib` / `ml` / `ml64` / `rc` / `cvtres` / `mt` / `undname` | `clang-cl` / `lld-link` / `llvm-lib` / `llvm-ml` / `llvm-ml64` / `llvm-rc` / `llvm-cvtres` / `llvm-mt` / `llvm-undname` | 既有 LLVM 工具；`llvm-ml` 判斷 ml64 名稱改為不分大小寫 |
| `nmake` | `llvm-nmake`（新） | NMAKE 相容：巨集與取代、檔名巨集與 D/F/B/R 修飾、推論規則與搜尋路徑、批次規則 `::`、`!IF`/`!INCLUDE` 等前置處理與運算式、行內檔案 `<<`、`@ - -n !` 修飾字、`cd`/`set` 在同一描述區塊內生效、TOOLS.INI、MAKEFLAGS、`/A /B /C /D /E /F /G /I /K /N /P /Q /R /S /T /U /X /Y`；額外的 `/J [N]` 平行建置，每個目標的輸出整段印出，批次規則依工作數拆分 |
| `dumpbin` | `llvm-dumpbin`（新） | `/HEADERS /EXPORTS /IMPORTS[:dll] /DEPENDENTS /SYMBOLS /RELOCATIONS /RAWDATA /DISASM /DIRECTIVES /SECTION /LINKERMEMBER /ARCHIVEMEMBERS /LOADCONFIG /TLS /CLRHEADER /PDBPATH /ALL /OUT /SUMMARY`，輸出版面比照原版 |
| `editbin` | `llvm-editbin`（新） | `/SUBSYSTEM /STACK /HEAP /LARGEADDRESSAWARE /DYNAMICBASE /NXCOMPAT /HIGHENTROPYVA /TSAWARE /APPCONTAINER /INTEGRITYCHECK /GUARD /ALLOWBIND /ALLOWISOLATION /OSVERSION /VERSION /SWAPRUN /SECTION /RELEASE`；`/BIND`、`/REBASE` 不支援 |
| `armasm64` | `llvm-armasm64`（新） | ARM64 / ARM64EC 組譯器，把 armasm 語法轉成 GNU 語法後交給 MC：`AREA`、`EXPORT`/`IMPORT`（含 `WEAK` 別名）、`PROC`/`ENDP`、`DCB`/`DCW`/`DCD`/`DCQ`、`SPACE`/`FILL`/`ALIGN`、`EQU`、`IF`/`ELIF`/`ELSE`、`WHILE`、`MACRO`（含 `$label`）、`GBL`/`LCL`/`SET`、`GET`/`INCLUDE`/`INCBIN`、`MAP`/`FIELD`、`%F`/`%B` 區域標籤；LLVM 擴充：`RN`/`DN`/`QN`/`SN` 暫存器別名、`DCI`、巨集參數預設值；選項 `-o -i -predefine -via -errors -machine -g -list -sourcelink -guard:ehcont -nologo -nowarn -noesc`；用到卻沒定義、也沒用 `IMPORT`/`EXTERN` 宣告的符號預設警告，加 `-undefined:error`（LLVM 擴充）改成錯誤。支援 Windows SDK 的 `kxarm64.h`/`kxarm64unw.h`（`NESTED_ENTRY`、`PROLOG_*`/`EPILOG_*`、`ARM64EC_ENTRY_THUNK` 等），會產生正確的 `.pdata`/`.xdata`；這兩個標頭含 C 前置處理指令，要先跑 `clang -E -P -x assembler-with-cpp`（ARM64EC 加 `-D_M_ARM64EC`）。也支援 `RELOC`、COMDAT 與 `ASSOC=` 區段、帶偏移的 `ALIGN`、`:RCONST:`。`-g` 產生和 armasm64 相同的 CodeView（`S_OBJNAME`、`S_COMPILE3`、行號表與檔案雜湊、`PROC` 的程序記錄、標籤與資料記錄，`-gh:SHA1`/`-gh:SHA256` 選演算法，`-gdwarf` 改寫 DWARF），`-sourcelink` 把 Source Link JSON 寫進物件檔，`-list` 寫清單檔。所有架構擴充（LSE、CRC32、AES、SHA、dot product、FP16、RCPC、SVE 等）都可以用。不需要 ARM 裝置，x64 主機即可交叉組譯；只編這個工具、手動測試和與 Microsoft `armasm64` 比對的方法見 [`tests/armasm64-compare`](tests/armasm64-compare/README.md) |

post-install 會在 `bin` 以 hardlink 建立上述 MSVC 名稱，全部指向 `llvm-msvc-shim`。轉接程式依自己的名稱決定要執行哪個工具：

- 預設（`LLVM_MSVC_TOOLS=auto`）：在 Visual Studio 開發環境中（vcvars 設了 `VCToolsInstallDir`，且 `VCToolsInstallDir\bin\Host<host>\<target>` 有同名工具）執行 Microsoft 原版，否則執行旁邊的 LLVM 工具。
- `LLVM_MSVC_TOOLS=llvm` 一律用 LLVM 工具；`LLVM_MSVC_TOOLS=msvc` 一律用原版（找不到時從 PATH 搜尋，跳過工具鏈自己的 bin，仍找不到則失敗）。
- `LLVM_MSVC_SHIM_VERBOSE=1` 會在 stderr 印出實際執行的程式。

參數（Windows 上為原始命令列）、標準輸入輸出與結束碼都原封不動傳遞。Microsoft 原版工具不隨工具鏈散布。

## NASM / YASM 工具

| 名稱 | 實作 | 說明 |
|---|---|---|
| `nasm` | `llvm-nasm`（新） | NASM 3.02 命令列：`-f bin/ith/srec/elf32/elf64/elfx32/win32/win64/macho32/macho64`（含 `elf`、`win`、`macho` 別名）、`-o`、`-D`/`-U`/`-I`/`-P`、`--before`/`--pragma`/`--bits`、`-E`、`-M`/`-MF`/`-MD`/`-MT`/`-MQ`/`-MP`/`-MW`、`-X gnu/vc`、`-s`、`-Z`、`-@` 回應檔、`NASMENV`；預設輸出檔名與錯誤訊息比照原版。`-f bin`/`ith`/`srec` 依 NASM 的規則排列 section（`org`、`start=`、`vstart=`、`align=`、`valign=`、`follows=`、`vfollows=`、`section.NAME.start`）並寫出 `[map]` 檔，輸出與 NASM 3.02 位元組一致。`aout`、`coff`、`obj`、`as86`、`ieee`、`dbg` 不支援；`-l`、`-g`、`-F` 警告後忽略 |
| `yasm` | `llvm-nasm`（以 yasm 名稱執行） | YASM 1.3.0 命令列：`-f`（含 `x64`）、`-m amd64/x32`、`-p nasm/gas`、`-r nasm/raw`（`-p gas` 時另有 `cpp`，呼叫 PATH 上的 `cpp` 或同目錄的 `clang`）、`-e`、`-M`、`-w`、`-E`；預先定義 `__YASM_*__` 巨集，win64 接受 `[proc_frame]` 等 SEH 指令與 yasm 的 win64 巨集。`-r raw` 仍會做 NASM 前置處理；`-p tasm`、`-f dosexe/rdf/xdf` 不支援 |
| `ndisasm` | `llvm-ndisasm`（新） | NDISASM 相容的反組譯器：`-b 16/32/64`、`-u`、`-o`、`-e`、`-s`、`-k`、`-a`/`-i`、`-p`、`-r` |

post-install 以一般 hardlink 建立 `nasm.exe`、`yasm.exe`、`ndisasm.exe`。`llvm-nasm` 依自己的名稱（結尾為 `yasm`）切換成 YASM 命令列；測試或其他名稱可在第一個參數用 `--yasm-cli`。

## 使用流程（Windows）

以 PowerShell 7、x64 主機和 `D:\Toolchain` 為例。在 `D:\source` 執行下列命令。先將本次更新的三個檔案放回原分支的 `llvm-project\portable-toolchain`，保留原有的 `runtimes_targets.cmake`、`post-install.ps1` 及其他腳本。以下指令假設已有可執行的 clang-cl、lld-link、llvm-rc、llvm-mt、Ninja、CMake 和原專案的第三方依賴。

### 1. 準備 sysroot 和執行期 DLL

請使用 [xwin 0.10.0](https://github.com/Jake-Shadle/xwin/releases) 或快取格式相容的版本。先閱讀 [Microsoft 授權條款](https://go.microsoft.com/fwlink/?LinkId=2086102)，同意後才使用 `-AcceptLicense`。每位使用者在本機下載 Microsoft 檔案。更新包只含腳本、設定與文件。

```cmd
cd D:\source
pwsh -NoProfile -File .\llvm-project\portable-toolchain\setup-sysroot.ps1 -Prefix D:\Toolchain -AcceptLicense -HostArch x64 -Arch x64,x86,arm64 -Full -SaveRedist
```

上例會準備完整開發環境，另存 VC 可轉散發套件。一般 LLVM 建置可省略 `-Full`。只要本機開發環境可省略 `-SaveRedist`。這些選項都不會在系統上執行安裝程式。

| PowerShell 參數 | 預設 | 效果 |
|---|---|---|
| `-ATL` | 開 | 讓 xwin 安裝 ATL。DIA 與 MFC 需要它 |
| `-DIA` | 開 | 取得 DIA 標頭、diaguids.lib 及 msdia140.dll |
| `-Runtime` | 開 | 部署 Release VC CRT DLL。選用 MFC 時同時部署 MFC DLL 與語言資源 |
| `-DebugLibs` | 開 | 保留 CRT Debug 程式庫，啟用 MFC 時也取得對應的 Debug 程式庫 |
| `-DebugSymbols` | 開 | 保留 xwin 和 MFC 套件已有的 PDB，不查詢符號伺服器，不改變 LLVM 建置類型 |
| `-MFC` | 關 | 加入 Unicode、MBCS 標頭、資源、靜態及匯入程式庫。需額外下載並預留數 GB 暫存空間 |
| `-DebugRuntime` | 關 | 啟用 xwin 的 Debug Runtime，另從 VSIX 取得 Debug CRT 及所選的 Debug MFC，僅供本機開發 |
| `-Full` | 關 | 啟用上述全部七項，優先於個別開關。架構仍依 `-Arch` 選取 |
| `-SaveRedist` | 關 | 另存 Microsoft 原版安裝程式、所選 Release DLL、逐檔雜湊清單與 ZIP |
| `-ReuseSysroot` | 關 | 接續已完成的 xwin splat，略過 xwin 執行、保留既有 CRT 與 SDK。適用於相同架構與選項的失敗重試 |
| `-RedistDir` | `<Prefix>\redist` | 指定匯出根目錄，指定時自動啟用保存 |

若要停用預設功能，在 PowerShell 7 直接呼叫腳本並傳入 `-DebugSymbols:$false` 等參數。停用 ATL 時須同時停用 DIA 並保持 MFC 關閉。若只想保留原版 VC 安裝程式，可用下面的命令。該命令仍會重建指定前綴的 sysroot 並關閉 DIA，範例特別使用獨立目錄。

```powershell
& .\llvm-project\portable-toolchain\setup-sysroot.ps1 -Prefix D:\RedistWork -AcceptLicense -Arch x64,x86,arm64 -Runtime:$false -DIA:$false -RedistDir D:\Packages
```

- 使用 `-Xwin D:\Tools\xwin.exe` 可指定執行檔。xwin 0.10.0 直接處理 CRT、Windows SDK、ATL 及指定的 Debug 選項。PowerShell 從它的 `sysroot\.xwin-cache\dl\manifest_17.json` 讀取對應的 `pkg_manifest_<sha256>.vsman`，依 CRT 版本與架構選取 MFC、DIA、Runtime 和原版安裝程式。套件從 Microsoft 下載，驗證 SHA-256 後才使用。清除快取不會刪除預設位置的匯出檔。
- `-HostArch` 預設為作業系統架構，必須與 LLVM 執行檔本身的架構相符。它會自動加入下載清單。在 Windows ARM64 上建置 x64 工具請指定 `-HostArch x64`。不同主機架構請使用不同安裝目錄。
- `-Arch` 可用 x86_64/x64、x86/i686、aarch64/arm64、aarch/arm 或 all。腳本會合併先前成功安裝的架構。新版 Windows SDK 缺少 ARM32，建議使用範例中的三個架構。套件清單沒有 ARM32 獨立安裝程式，若選擇 ARM32，腳本會提示該架構只保存可取得的 DLL。
- xwin 會重新產生 CRT 和 SDK。重跑時請保留所需開關並關閉占用 DLL 的工具。關閉某個選項會停止該次部署，已安裝到 bin 的舊檔案不會自動刪除。匯出只讀取本次選取並驗證的套件，不會掃描既有 bin。

| 位置（相對於安裝目錄） | 用途 |
|---|---|
| `sysroot\msvc\VC\Tools\MSVC\<版本>\include` | ATL 標頭與可選的 MFC 標頭、資源 |
| `sysroot\msvc\VC\Tools\MSVC\<版本>\lib\<架構>` | CRT、ATL、選用的 MFC 程式庫及可用符號 |
| `sysroot\msvc\DIA SDK` | DIA SDK 的 include、lib、bin。x64 子目錄為 amd64 |
| `bin`、`bin\<triple>` | 主機、其他架構的 Release DLL 及 msdia140.dll |
| `sysroot\msvc\debug_nonredist\<架構>` | 本機 Debug DLL。請只在除錯工作階段將相符目錄加入 PATH |
| `sysroot\msvc\VCR` | xwin 的 Debug Runtime 原始輸出。若找不到同架構的 ucrtbased.dll，腳本會警告，部分 /MDd 程式可能無法啟動 |

### xwin 完成後遇到 Missing or corrupt xwin catalog

若 xwin 已完成 CRT、ATL 與 Windows SDK 的 splat，舊版腳本卻在第 118 行停止，請保留原本的 sysroot 和 `.xwin-cache`。更新腳本後，從原本的工作目錄以相同參數加上 `-ReuseSysroot` 接續。以下整行可直接貼到 CMD 或 PowerShell。

```cmd
pwsh -NoProfile -File .\llvm-project\portable-toolchain\setup-sysroot.ps1 -Prefix D:\Toolchain -AcceptLicense -HostArch x64 -Arch x64,x86,arm64 -Full -SaveRedist -ReuseSysroot
```

此模式略過 xwin，仍會檢查 sysroot、處理 DIA 和 MFC、驗證及部署 DLL、產生散發包。若是首次安裝、xwin 本身失敗、變更 xwin 選項或新增架構，請去掉 `-ReuseSysroot` 重新執行。保留下載快取即可沿用已取得的套件。

xwin 以通道清單中的識別值命名 `pkg_manifest_<識別值>.vsman`。這個值有時和 Microsoft 實際提供的 JSON 檔案 SHA-256 不同。新版腳本對 17.14.37906.3 使用已從 Microsoft 核對的內容雜湊。其他版本若沒有相符的已知雜湊，會使用該通道指定的 Microsoft HTTPS 網址重新取得清單，核對建置版本及套件列表後快取實際雜湊。此步驟不會略過 VSIX 或 EXE 的 SHA-256 檢查。

### 保存與驗證可轉散發套件

每次匯出會建立 `<RedistDir>\VC-<CRT版本>-<UTC時間戳>\`，保留前次輸出。下列路徑都相對於該目錄。

| 輸出 | 內容 |
|---|---|
| `files\installers\VC_redist.<架構>.exe` | Microsoft 原版離線安裝程式，取自該份清單的 Microsoft.VisualCpp.Redist.14.Latest |
| `files\app-local\<架構>\` | 依開關匯出 Release CRT、MFC、MFC 語言 DLL 和 msdia140.dll。只將程式所需的同架構檔案部署到執行檔旁 |
| `files\manifest.json` | CRT 版本、通道識別值 catalogId、清單實際 SHA-256 與建置版本、選取架構、每個檔案的相對路徑、大小及 SHA-256 |
| `redist.zip`、`redist.zip.sha256` | 前述 files 內容及整包檢查碼。ZIP 根目錄直接包含 manifest.json |

可用以下 PowerShell 7 指令驗證最新一次預設匯出。

```powershell
$pkg = Get-ChildItem D:\Toolchain\redist -Directory -Filter 'VC-*' | Sort-Object LastWriteTimeUtc -Descending | Select-Object -First 1
if (!$pkg) { throw 'No saved package' }
$zip = Join-Path $pkg.FullName 'redist.zip'
$expected = ((Get-Content -LiteralPath "$zip.sha256" -Raw) -split '\s+')[0]
if ((Get-FileHash -LiteralPath $zip -Algorithm SHA256).Hash -ne $expected) { throw 'ZIP SHA-256 mismatch' }
$files = Join-Path $pkg.FullName 'files'
$meta = Get-Content -LiteralPath (Join-Path $files 'manifest.json') -Raw -Encoding UTF8 | ConvertFrom-Json
foreach ($item in $meta.files) {
    $file = Join-Path $files $item.path
    if (!(Test-Path -LiteralPath $file -PathType Leaf) -or (Get-FileHash -LiteralPath $file -Algorithm SHA256).Hash -ne $item.sha256) {
        throw "Missing or corrupt file: $file"
    }
}
Write-Host "Verified $($meta.files.Count) files"
```

匯出排除 Debug、PDB、標頭、開發程式庫、VSIX、完整 SDK 和 LLVM 本體。外發前請確認你的授權及 [Microsoft VS 2022 可轉散發清單](https://learn.microsoft.com/zh-tw/visualstudio/releases/2022/redistribution)。安裝 VC Runtime 仍需另行處理使用 DIA 的程式所需的 msdia140.dll。

### 2. 設定與建置

GPU 目標需要能匯入 yaml 的 Python，必要時為建置使用的 Python 執行 `python -m pip install pyyaml`。原設定保留 `/MD`、Full LTO 和 `D:\source\LLVM` 的預編譯依賴。建置期間讓剛產生的工具能在 PATH 找到執行期 DLL。

```cmd
set PATH=D:\Tools\LLVM\bin;D:\Toolchain\bin;%PATH%
cmake -S llvm-project/llvm -B build -G Ninja -C llvm-project/portable-toolchain/build_llvm_full.cmake
cmake --build build --target install
pwsh -NoProfile -File .\llvm-project\portable-toolchain\post-install.ps1 -Prefix D:\Toolchain -DepDir D:\source\LLVM
```

可沿用相同原始碼、產生器與主機編譯器的舊 build 目錄。必須重跑帶 `-C` 的 CMake 命令，才能更新 `LLVM_WINSYSROOT`、`MSVC_DIA_SDK_DIR`、`DIASDK_INCLUDE_DIR`、`DIASDK_LIBRARIES` 和 `LLVM_ENABLE_DIA_SDK`。編譯參數變更會讓 Ninja 重編受影響的檔案。建議使用不含空白的安裝路徑。

原分支的 post-install 仍負責 Python、壓縮函式庫等第三方依賴和工具別名。若你另有從 VS 複製 DLL 的自訂步驟，請停用該步驟以免覆蓋已驗證的檔案。此設定不下載 Windows 作業系統的 UCRT，也不替代原有的 Python、Lua、zlib 等依賴。

### 3. 驗證

```powershell
Select-String -Path .\build\CMakeCache.txt -Pattern '^(LLVM_WINSYSROOT|MSVC_DIA_SDK_DIR|DIASDK_INCLUDE_DIR|DIASDK_LIBRARIES|LLVM_ENABLE_DIA_SDK):'
Get-ChildItem D:\Toolchain\bin\*.dll -Include msdia140.dll,msvcp140*.dll,vcruntime140*.dll
$pt = '.\llvm-project\portable-toolchain'
pwsh -File "$pt\verify-stage1.ps1" -Prefix D:\Toolchain
pwsh -File "$pt\verify-stage2.ps1" -Prefix D:\Toolchain
pwsh -File "$pt\verify-runtimes.ps1" -Prefix D:\Toolchain
```

第二階段可另加 `-ZlibNgSrc D:\src\zlib-ng`。在未安裝 Visual Studio 的 Windows 電腦，將一份有效的 PDB 放到目前目錄並命名為 `test.pdb`，執行以下命令確認 DIA 能載入。已註冊的 DIA 可能優先被使用，因此只在裝有 VS 的電腦上測試無法驗證隨附 DLL。

```powershell
& D:\Toolchain\bin\llvm-pdbutil.exe pretty -compilands .\test.pdb
```

### 4. 可選：PGO 建置

預設關閉。PGO 以實際執行 clang 與 lld 收集的設定檔最佳化工具鏈本身（clang、lld 與它們共用的 LLVM 程式碼），不影響產出程式的行為。BOLT 只支援 ELF，無法用於 Windows 的 PE 執行檔，所以這裡只用 PGO。

```cmd
set PATH=D:\Tools\LLVM\bin;D:\Toolchain\bin;%PATH%
pwsh -NoProfile -File .\llvm-project\portable-toolchain\build-pgo.ps1 -Prefix D:\Toolchain
cmake -S llvm-project/llvm -B build -G Ninja -DPORTABLE_PGO_PROFILE=D:/source/build-pgo/ir.profdata -C llvm-project/portable-toolchain/build_llvm_full.cmake
cmake --build build --target install
```

`build-pgo.ps1` 依序執行：

1. 在 `build-pgo\ir-build` 以 `-DPORTABLE_PGO=IR` 建置插樁版 clang 與 lld（不用 LTO、不建 runtimes、其餘設定與正式建置相同），安裝到 `build-pgo\ir-install`，並建立指向 `<Prefix>\sysroot` 的 junction，讓插樁版和安裝後的工具鏈一樣使用可攜 sysroot。
2. 訓練：以 clang、clang++、clang-cl 編譯連結小程式（含 `-flto -ffat-lto-objects`、除錯資訊、i686 與 arm64 編譯），再用插樁版 clang-cl + lld-link 以 Full LTO 與 fat LTO 物件建置部分 LLVM（`-TrainingTargets`，預設 `llvm-tblgen;llvm-as;llvm-dis;LLVMAnalysis;LLVMX86CodeGen`）。
3. 以 `llvm-profdata merge` 合併成 `build-pgo\ir.profdata`。

| 參數 | 預設 | 效果 |
|---|---|---|
| `-ContextSensitive` | 關 | 再做一輪 CS-PGO：以 `ir.profdata` 加 `-DPORTABLE_PGO=CSIR` 建置第二個插樁版（保留 Full LTO，插樁在 lld-link 的 LTO 後端），重新訓練後合併成 `cs.profdata`。效果較好，但插樁版也要 Full LTO 連結，時間約多一次完整建置 |
| `-TrainingLTO` | `Full` | 訓練用 LLVM 建置的 LTO 模式（`Full`、`Thin`、`OFF`），非 `OFF` 時同時產生 fat LTO 物件 |
| `-TrainingSource` | 無 | 額外的 CMake 專案目錄（可多個），以插樁版 clang-cl 與 lld-link 建置，用來加入你自己常編譯的程式 |
| `-TrainingTargets` | 見上 | 訓練用 LLVM 建置的 ninja 目標 |
| `-InstrumentTargets` | 與正式建置相同（all） | 插樁建置的 `LLVM_TARGETS_TO_BUILD`，例如 `X86;AArch64` 可縮短時間，未訓練的後端本來就沒有資料 |
| `-Stage` | `All` | `Build` 只建插樁版；`Train` 沿用插樁版重新訓練（會清除舊的 .profraw）；`Merge` 只合併 |
| `-WorkDir` | `.\build-pgo` | 工作目錄 |
| `-Jobs` | ninja 預設 | 平行工作數 |

- 插樁版連結需要 `clang_rt.profile.lib`，CMake 從 PATH 上的宿主 clang-cl 的 compiler-rt 目錄找；官方 LLVM Windows 版與本工具鏈都有。
- 用 `-ContextSensitive` 時把正式建置的 `PORTABLE_PGO_PROFILE` 改成 `cs.profdata`。
- 手動方式：`-DPORTABLE_PGO=IR`（或 `CSIR` 加 `-DPORTABLE_PGO_PROFILE=<IR 設定檔>`）寫在 `-C` 之前即為插樁建置，會強制只建 clang、lld 並略過 runtimes，請用獨立的 build 目錄。
- 正式建置的 `-DPORTABLE_PGO_PROFILE=` 設為空字串即可關閉，會一併清掉先前設定的 `LLVM_PROFDATA_FILE`。原始碼變更後舊設定檔仍可使用，變動的函式只是沒有設定檔資料（可能出現 profile hash mismatch 警告），變動多時建議重新產生。

## Objective-C 與 GNUstep（`sysroot/gnustep`）

`gnustep/` 以 CMake 建置 libffi、libobjc2 與 gnustep-base（Foundation），另可選擇建置 gnustep-gui 等程式庫（見「可選程式庫（實驗性）」），不需要 bash、autotools、GNU make 或 gnustep-make。`build-gnustep.cmake` 下載固定版本的原始碼、核對 commit，再依目標建置各種變體並安裝到 `<prefix>\sysroot\gnustep`。需要 Git、CMake 3.20 以上（部分可選程式庫需要 3.24 或 3.26，見下）、Ninja 和已安裝的本工具鏈（MSVC 目標另需 `sysroot\msvc`）。

```cmd
cmake -DPREFIX=D:/Toolchain -P llvm-project/portable-toolchain/gnustep/build-gnustep.cmake
cmake -DPREFIX=D:/Toolchain "-DTARGETS=x86_64-pc-windows-msvc;aarch64-pc-windows-msvc" -P llvm-project/portable-toolchain/gnustep/build-gnustep.cmake
```

| 參數 | 預設 | 說明 |
|---|---|---|
| `PREFIX` | 必填 | 工具鏈安裝目錄 |
| `TARGETS` | `x86_64-pc-windows-msvc` | 目標 triple，可多個 |
| `LINKAGES` | `SHARED;STATIC` | libobjc 與 gnustep-base 的 DLL 與靜態庫 |
| `CRTS` | `DLL;STATIC` | 只用於 MSVC 目標：/MD 與 /MT |
| `WORK_DIR` | `.\gnustep-work` | 原始碼與建置目錄（路徑參數可用反斜線或相對路徑，相對於執行腳本的目錄）；`CLANG`、`CLANGXX` 或 `RC` 與上次不同時，腳本刪除該目標的舊建置目錄後重建（建置目錄會保留第一次設定的編譯器） |
| `CLANG`、`CLANGXX` | `<PREFIX>\bin\clang`、`clang++` | 編譯器 |
| `ICU` | Windows 目標開、其他關 | 是否使用 ICU（見下方「與上游建置的差異」）；`COREBASE=ON` 且未指定時開啟 |
| `ZLIB`、`LIBXML2`、`LIBXSLT`、`LIBDISPATCH`、`LIBCURL`、`COREBASE`、`GUI` | 關 | 可選程式庫，見「可選程式庫（實驗性）」 |
| `LIBCURL_TLS` | 開 | libcurl 的 TLS（Windows 為 Schannel，其他為系統的 OpenSSL）；關閉時不支援 https |
| `TOOLS`、`GNUSTEP_MAKE` | 關 | gnustep-base 的命令列工具、gnustep-make，見「gnustep-make 與命令列工具（實驗性）」 |
| `GUI_BACKEND` | `auto` | `auto`：Windows 為 win32 + winlib，其他為 x11 + cairo；`headless`：不繪圖的後端 |
| `RC` | `CLANG` 旁的 `llvm-rc` | MSVC 目標一律需要（CMake 會啟用 RC 語言）；MinGW 目標只有可選程式庫的資源檔使用 |
| `FETCH_ONLY` | 關 | 只下載並核對原始碼 |

| 原始碼 | 版本 | commit | 授權 |
|---|---|---|---|
| libffi | v3.5.2 | `e2eda0cf72a0` | MIT |
| libobjc2 | v2.3 | `e877e782fb96` | MIT |
| robin-map（libobjc2 使用） | v1.4.1 | `bd14e6830a14` | MIT |
| gnustep-base（libs-base） | base-1_32_0 | `15dd3752e86c` | LGPL 2.1 以上（`gdnc`、`gdomap` 為 GPL 2 以上） |
| gnustep-make（tools-make，`GNUSTEP_MAKE`） | make-2_9_4 | `14b3387a721c` | GPL 3 以上 |
| zlib（`ZLIB`、`GUI`） | v1.3.1 | `51b7f2abdade` | zlib |
| libxml2（`LIBXML2`、`LIBXSLT`、`GUI`） | v2.13.5 | `de918d45e1b2` | MIT |
| libxslt（`LIBXSLT`） | v1.1.42 | `165219e5a3fc` | MIT |
| swift-corelibs-libdispatch（`LIBDISPATCH`、`LIBCURL`） | swift-6.4.4-RELEASE | `024805abec6d` | Apache 2.0 |
| curl（`LIBCURL`） | curl-8_11_1 | `75a2079d5c28` | curl（MIT 類） |
| gnustep-corebase（`COREBASE`） | master（0.1.1 之後沒有發行版） | `67a6f90601e7` | LGPL 2.1 以上 |
| libtiff（`GUI`） | v4.7.0 | `9dff73bebc56` | libtiff（BSD 類） |
| libpng（`GUI`） | v1.6.44 | `f5e92d76973a` | PNG Reference Library License v2 |
| gnustep-gui（libs-gui，`GUI`） | gui-0_33_0 | `0f05c42f426b` | LGPL 2 以上，但程式庫內的 `GSIconManager.m` 為 GPL 3 以上（`make_services` 也是 GPL 3 以上），見下方「授權」 |
| gnustep-back（libs-back，`GUI`） | back-0_33_0 | `6e815e92b489` | LGPL 2 以上（`gpbs` 為 GPL 3 以上） |

目標與宿主不同（作業系統或架構）時以交叉建置設定，需要執行測試程式的檢查改用目標平台的已知結果。安裝配置：

| 目錄 | 內容 |
|---|---|
| `include` | `objc\`、`Foundation\`、`GNUstepBase\`、`CoreFoundation\`、`Block.h` |
| `include\<triple>\GNUstepBase` | 該目標的 `GSConfig.h` |
| `lib\<triple>` | /MD（非 MSVC 目標則是唯一一份）：MSVC 為 `objc.lib`、`gnustep-base.lib`（DLL 的 import library）與 `libobjc.lib`、`libgnustep-base.lib`、`libgnustep-ffi.lib`（靜態）；MinGW 為 `libobjc.dll.a`、`libobjc.a` 等；Linux 為 `.so` 與 `.a` |
| `lib\<triple>\mt` | MSVC /MT 的同一組檔案 |
| `lib\<triple>\libgnustep-base.deps` | 非 Windows 目標：靜態 `libgnustep-base.a` 需要的系統程式庫，一行一個 `-l<name>`（含 ICU），由 clang 讀取 |
| `bin\<triple>[\mt]` | Windows 的 `objc.dll`、`gnustep-base-1_32.dll` 與 `GNUstep.conf`（Linux 在 `lib\<triple>`）；所有目標的 `gdnc`，以及 MSVC 以外的 `gdomap` |
| `share\GNUstep` | gnustep-base 的資源（含時區資料與 DTD）、各元件授權文字、`sources.txt`（建置所用的 commit；分次建置時會累加，同一份原始碼以最後一次為準） |

### 使用

```cmd
clang main.m -o main.exe                     :: /MT（MSVC 預設），連結 DLL
clang main.m -fms-runtime-lib=dll -o main.exe :: /MD
clang main.m -static-libobjc -o main.exe      :: 靜態連結 libobjc 與 gnustep-base
clang -c a.m b.m && clang a.o b.o -fobjc-link-runtime -o app.exe
```

- 編譯 Objective-C 時 clang 自動加入：`-fobjc-runtime=gnustep-2.2`、`-fblocks`、`-DGNUSTEP -DGNUSTEP_BASE_LIBRARY=1 -DGNUSTEP_RUNTIME=1 -D_NONFRAGILE_ABI=1 -D_NATIVE_OBJC_EXCEPTIONS`、Windows 共享時 `-DGNUSTEP_WITH_DLL`、靜態時 `-DOBJC_STATIC`（COFF 另加 `-static-libclosure`），以及 `include\<triple>`、`include`。使用者的 `-D`/`-U` 在後，可覆蓋。`-fobjc-exceptions` 本來就是 Objective-C 的預設。
- 只有 Objective-C/Objective-C++ 原始檔、且執行期是 GNUstep 時才套用（`-fgnu-runtime` 在 non-fragile ABI 下就是 GNUstep 執行期，同樣套用）：寫明 `-fobjc-runtime=gcc`、`-fobjc-runtime=objfw`、`-fno-objc-nonfragile-abi` 或 `-fobjc-abi-version=1` 時不使用；`-fobjc-runtime=gnustep-2.0` 等其他 GNUstep 版本仍使用。Darwin 目標不使用。`-nostdinc` 不加標頭；`-nodefaultlibs` 只加程式庫目錄；`-nostdlib` 都不加。
- 只連結 `.o` 時不會自動連結 GNUstep，需加 `-fobjc-link-runtime` 或自行寫 `-lgnustep-base -lobjc`（程式庫目錄一律會加入）。目錄裡不屬於 GNUstep 的靜態庫檔名都有 `gnustep-` 前綴（例如 `libgnustep-ffi.a`、`libgnustep-z.a`），一般 C/C++ 程式的 `-lffi`、`-lz`、`-lpng` 不會用到它們。
- clang-cl 也接受 `-static-libobjc` 與 `-no-gnustep-sysroot`；其他只有 clang 認得的選項以 `/clang:` 傳入（例如 `/clang:-fobjc-link-runtime`）。
- MinGW 的 Objective-C 必須以 lld 連結，GNU ld 不能；本工具鏈的 clang 預設就用 lld，其他 clang 需加 `-fuse-ld=lld`。
- MSVC 目標依 CRT 選 `lib\<triple>` 或 `lib\<triple>\mt`（判斷方式同 libc++：最後一個 `/MD`、`/MT`，`-fms-runtime-lib=` 優先）；`/MDd`、`/MTd` 會使用 release CRT 版本的程式庫，不建議。該目錄沒有 libobjc 時發出 `-Wgnustep-sysroot` 警告並不使用 sysroot。
- `-no-gnustep-sysroot` 完全不使用 sysroot（巨集、標頭、程式庫與預設的執行期、blocks 都回到上游行為），建置 sysroot 本身時使用。建置系統把它或 `-static-libobjc` 傳給 C 原始檔也不會有未使用參數的警告。
- `-static-libobjc`（MinGW 的 `-static` 亦同）以 whole-archive 連結 `libgnustep-base` 與 `libobjc`：類別與 category 只在執行期查找，一般的靜態連結會漏掉它們而在啟動時當掉。MSVC 靜態庫的 Windows 系統程式庫已記錄在物件的 `/DEFAULTLIB`；MinGW 與 Linux 由 clang 補上系統程式庫與 C++ 標準程式庫（libobjc 含 C++）。MinGW 共享連結也會加 C++ 標準程式庫，因 `@catch` 使用 C++ 的例外處理。
- Linux（glibc）請用 `-static-libobjc`，不支援完整 `-static`：可以連結，但 gnustep-base 以 `dladdr` 找自己的位置，靜態 glibc 下失敗，程式啟動時在 `NSSearchPathForDirectoriesInDomains` 中止（`Path utilities without initialisation!`）。這是上游限制。
- 只建置靜態庫（`-DLINKAGES=STATIC`）的目錄沒有共享的 libobjc，clang 對該目錄自動當作 `-static-libobjc`（巨集與連結方式都一致）。
- Linux 靜態連結的系統程式庫來自建置寫出的 `libgnustep-base.deps`（沒有這個檔的舊 sysroot 使用 `-lm -ldl -lrt -lpthread`）。依賴的程式庫（例如 ICU）不在連結器的預設目錄時，檔內另有 `-L<目錄>`；這些 `-L` 排在 clang 自己加入的系統目錄之後，兩處都有同名程式庫時用系統的。clang 只採用檔內 `-l`、`-L` 開頭的行。
- 與 `gnustep-config --objc-flags` 的差異：不加 `-fno-strict-aliasing`；程式若以不同型別的指標存取同一塊記憶體，需自行加上。
- 與 `gnustep-config --base-libs` 的差異：不加 `-rdynamic`、`-pthread`、`-latomic`、`-lresolv`。這份 gnustep-base 在 glibc 上只依賴 libobjc、libm、libgcc_s、libc（`readelf -d` 的 NEEDED），不需要後兩者；執行期查類別不需要 `-rdynamic`，只有希望 `NSException` 的呼叫堆疊顯示執行檔內的函式名稱時才需要自行加 `-rdynamic`；程式自己用到 pthread 時照常加 `-pthread`。
- MSVC 目標的 `-static-libobjc` 同時影響編譯（`-DOBJC_STATIC` 或 `-DGNUSTEP_WITH_DLL`、`-static-libclosure`）與連結，分開編譯與連結時兩邊都要一致，否則會出現 `__imp_` 未定義或 LNK4217 之類的連結錯誤或警告。
- 以 `-static-libobjc` 連結 MinGW 或 MSVC 程式時，lld 會印出約 180 行 LNK4217 警告（`NSConstantString` 等在 COFF 上一律以 dllimport 參照，卻在同一個程式內定義），無害，可以忽略；MSVC 目標可加 `-Wl,/ignore:4217` 關掉。
- MSVC 共享連結：只以 `@class` 前置宣告、沒有匯入標頭就對該類別傳訊息的檔案，連結時會報 `undefined symbol: $_OBJC_REF_CLASS_<類別>`，因為編譯器不知道類別來自 DLL；匯入宣告該類別的標頭即可。
- Windows 共享連結時 clang 一律從 gnustep-base 匯入一個函式（`NSLog`），使程式一定載入 gnustep-base 的 DLL；否則只對短字串常值（64 位元目標編成 tagged pointer）傳訊息的程式不會載入它，執行時找不到字串類別。

### 部署

- Linux 共享：程式不帶 rpath，執行時需要 `LD_LIBRARY_PATH` 或連結時加 `-Wl,-rpath,<prefix>/sysroot/gnustep/lib/<triple>`；隨程式散發時可把 `.so` 放在程式旁並用 `-Wl,-rpath,'$ORIGIN'`（`GNUstep.conf` 也一併放在 `.so` 旁）。
- 共享：把 `bin\<triple>[\mt]` 的 `objc.dll`、`gnustep-base-1_32.dll`（MinGW 為 `libobjc.dll`、`gnustep-base-1_32.dll`，另需 C++ 標準程式庫的 DLL）、`GNUstep.conf` 放在 exe 旁，`GNUstep.conf` 的路徑相對於該檔所在目錄，預設指向 `..\..\share\GNUstep\Library`，搬移時一併保留 `share\GNUstep` 的相對位置或修改 `GNUstep.conf`。
- 靜態：`GNUstep.conf` 從 exe 所在目錄讀取，路徑相對於 exe 所在目錄；可複製 `bin\<triple>[\mt]\GNUstep.conf` 後把 `GNUSTEP_SYSTEM_LIBRARY` 改成資源的實際相對位置（例如 `./GNUstep/Library`，並複製 `share\GNUstep\Library`）。沒有 `GNUstep.conf` 或路徑不對時，`[NSBundle bundleForLibrary:@"gnustep-base"]` 為 nil，需要資源的功能失效。不需要資源（時區、本地化字串、字元集對照等）的程式可以只帶 exe。Windows 上不在 GNUstep Tools 目錄的程式（共享或靜態連結都一樣）第一次用到主 bundle 時會印出 `NSBundle -initWithPath: requires absolute path names, given '/no-bundle-for-<程式名稱>'`：上游 `NSBundle.m` 找不到工具的 bundle 時以 `/no-bundle-for-<程式名稱>` 當作主 bundle 的路徑，這在 Windows 不是絕對路徑。屬上游行為，與 `GNUstep.conf` 無關，可以忽略；Linux 不會出現。
- `gdnc`：`NSDistributedNotificationCenter`、`NSHTTPCookieStorage` 與 `NSURLConnection`（一般 http 也是）會啟動它，從 `GNUstep.conf` 的 `GNUSTEP_SYSTEM_TOOLS` 尋找，找不到時再找 `PATH`；都沒有時丟出 `Unable to find the gdnc tool.`。使用這些類別的程式要一併帶上它，靜態連結的程式旁邊沒有 `GNUstep.conf` 時尤其要注意。它與共享的程式庫一起建置，只建 `STATIC` 時沒有。
- `gdomap`（MSVC 以外的目標）：`NSSocketPortNameServer` 使用它，預設使用 538 埠，需要 root 權限啟動。
- MSVC /MT：每個 DLL（`objc.dll`、`gnustep-base-1_32.dll`）與 exe 各自帶一份靜態 CRT，`errno`、locale、`FILE*`、`malloc` 的記憶體都不共用；不要跨 DLL 傳遞 `FILE*` 或用另一邊的 `free` 釋放記憶體（GNUstep 的 API 本身不這樣做）。需要共用 CRT 狀態時用 /MD。
- MSVC 的建置結果不可放進發行套件：`sysroot\msvc` 是使用者依 Microsoft 授權自行下載的檔案，用它建出的 /MT DLL 與靜態庫內含 Microsoft 的靜態 CRT 程式碼，/MD 版本依賴 Microsoft 的 CRT。發行工具鏈時只附建置腳本，由使用者在取得 `sysroot\msvc` 後自行建置；MinGW 與 Linux 的結果不受此限。
- 授權：gnustep-base 為 LGPL 2.1 以上。散發靜態連結的程式時，LGPL 要求讓使用者能以修改過的程式庫重新連結（例如提供目的檔）；共享連結只需附上授權與原始碼取得方式。授權文字在 `share\GNUstep\licenses`。

### 可選程式庫（實驗性）

`build-gnustep.cmake` 的下列開關預設全部關閉。關閉時 libobjc 與 gnustep-base 的建置方式不變，只有 MinGW 的共享 gnustep-base 改以 `--export-all-symbols` 連結（見下方的上游問題）。

開啟 `LIBDISPATCH` 或 `LIBCURL` 需要 CMake 3.26 以上（swift-corelibs-libdispatch 的要求），開啟 `ZLIB`、`LIBXML2`、`LIBXSLT` 或 `GUI` 需要 3.24 以上（靜態變體以 `ZLIB_USE_STATIC_LIBS` 找靜態 zlib，較舊的版本會找到共享版）；版本不足時腳本會停止。開啟後每個開關依 `LINKAGES`、`CRTS` 為每種變體各建一份，與 gnustep-base 一起安裝到同一個 sysroot。同一目標的所有變體共用 `include\<triple>` 的 `GSConfig.h` 等標頭，因此必須以相同開關建置（腳本一次建置全部變體即符合）；選項不同的變體在安裝時會停止，而不是互相覆蓋。

```cmd
cmake -DPREFIX=D:/Toolchain -DZLIB=ON -DLIBXSLT=ON -DLIBCURL=ON -DGUI=ON -P llvm-project/portable-toolchain/gnustep/build-gnustep.cmake
```

| 開關 | 內容 | 帶動 |
|---|---|---|
| `ZLIB` | gnustep-base 的 gzip（`NSData` 等） | |
| `LIBXML2` | `NSXMLDocument`、`NSXMLElement`、XPath、`GSXML` | |
| `LIBXSLT` | `GSXML` 的 XSLT | `LIBXML2` |
| `LIBDISPATCH` | libdispatch（GCD），使用 libobjc2 的 blocks 執行期；`NSOperationQueue` 等改用它 | |
| `LIBCURL` | `NSURLSession` | `LIBDISPATCH` |
| `COREBASE` | gnustep-corebase（CoreFoundation，`-lgnustep-corebase`） | 未指定 `ICU` 時開啟 ICU |
| `GUI` | gnustep-gui（AppKit，`-lgnustep-gui`）、gnustep-back，以及工具程式 `gpbs`、`make_services` | `ZLIB`、`LIBXML2`（gnustep-gui 使用 `NSXMLElement`），並建置 libtiff、libpng |

- 依目標略過（建置時以訊息說明，其他部分照常）：libdispatch 與 libcurl 在 MinGW 與 i686 Windows 不建置（上游 libdispatch 不支援）；gnustep-corebase 在 MinGW 不建置（需要 ICU，MinGW 沒有 `icu.h`）。
- 所有 C 程式庫都以各自上游的 CMake 建置，不需要 autotools；GNUstep 程式庫（corebase、gui、back）由 `cmake\gnustep-*.cmake` 建置，檔案清單取自上游的 `GNUmakefile`，`config.h` 依 `configure.ac` 的檢查產生。
- 共享：依賴的 DLL（`zlib1.dll`、`libxml2.dll`、`dispatch.dll`、`libcurl.dll`、`tiff.dll` 等，MinGW 為 `lib*.dll`）與 gnustep-base 一起放在 `bin\<triple>[\mt]`，Linux 的 `.so` 在 `lib\<triple>`；不安裝這些依賴的 import library 與標頭，`-l` 不會意外找到它們（libdispatch 例外，標頭在 `include\<triple>\dispatch`，因 `GSConfig.h` 會包含它）。
- 靜態：每個 archive 以固定名稱安裝（`libdispatch`，以及 `libgnustep-z`、`-xml2`、`-xslt`、`-curl`、`-tiff`、`-png`，MSVC 為 `.lib`；前綴的作用見「使用」）。COFF 的物件以 `/DEFAULTLIB` 記錄需要的程式庫；ELF 以 `lib<name>.deps` 記錄，依連結次序寫出，依賴在 sysroot 外時寫 `-L<目錄>`。clang 以 `-static-libobjc` 連結時讀取 `libgnustep-base.deps`，程式寫了 `-lgnustep-gui`、`-lgnustep-corebase` 時同樣改為 whole-archive 並讀取它們的 `.deps`；`-ldispatch` 改為靜態的 libdispatch（旁邊的 import library 或 `.so` 不會被選上）。直接使用 CoreFoundation 或 libdispatch API 的程式，共享與靜態都要寫 `-lgnustep-corebase`、`-ldispatch`。
- 靜態 libdispatch：gnustep-base 的設定檢查只編譯不連結（libdispatch 此時是靜態庫或尚未建好）；Windows 靜態連結時，sysroot 有 libdispatch 的標頭才由 clang 另加 `-Ddispatch_STATIC`。
- gnustep-back：共享建置時是 bundle，安裝在 `bin\<triple>[\mt]\Library\Bundles\libgnustep-back-033.bundle`（Linux 在 `lib\<triple>\Library\Bundles`），`GNUstep.conf` 的 `GNUSTEP_NETWORK_LIBRARY` 指向該 `Library`，gnustep-gui 在執行期載入；靜態建置時是 `libgnustep-back` 靜態庫，以 `-static-libobjc -lgnustep-gui` 連結時 clang 自動在 gnustep-gui 之後以 whole-archive 連結它。部署時連同 `Library\Bundles` 一起複製。
- 工具程式 `gpbs`、`make_services` 只在共享建置時建置，安裝在 `bin\<triple>[\mt]`；`GNUstep.conf` 的 `GNUSTEP_SYSTEM_TOOLS` 指向該處。gnustep-gui 需要時自動啟動 `gdnc` 與 `gpbs`。靜態連結的 GUI 程式也需要 exe 旁的 `GNUstep.conf`（指向共享建置的工具目錄），否則找不到 `gdnc` 而顯示例外對話框；這是上游行為。
- `GUI_BACKEND=headless` 的後端不繪圖、沒有視窗，供不需要畫面的程式（例如只用 `NSImage` 轉檔或測試）使用。
- Linux 的 x11 + cairo 後端使用系統的 X11（libX11、libXext、libXt、libXmu、libXft、libXrender；有 libXfixes、libXcursor、libXrandr 時也會使用）、Freetype、Fontconfig 與 cairo 的開發檔（上游 cairo 只能用 meson 建置，因此不自行建置）。Windows 的 win32 + winlib 後端只用 Windows SDK。
- 共享的 gnustep-gui 另有執行期載入的 bundle，與 gnustep-back 放在同一個 `Library`：`Bundles\TextConverters\RTFConverter.bundle`（RTF）、`ColorPickers\*.bundle`（`NSColorPanel` 的三種選色器）、`Bundles\GSPrinting`（Windows 為 `GSWIN32`，其他為 `GSLPR`）、`Bundles\libgmodel.bundle`（`.gmodel`），以及工具程式 `set_show_service`、`gopen`、`gclose`、`gcloseall`。靜態連結的程式不能載入這些 bundle，因此沒有 RTF、選色器與列印。
- gnustep-gui 不建置需要其他程式庫的功能：jpeg、gif、ImageMagick、aspell（拼字檢查服務）、CUPS、音效與語音，與 `configure` 找不到這些依賴時相同。
- corebase：由 CFString 建立的字串對 `uppercaseString` 回傳 `nil`（上游 `NSCFString` 的限制），`length`、`stringWithFormat:` 與 CF 函式正常。
- https 只有 `NSURLSession`（`LIBCURL=ON`）可用；`NSURLConnection` 與 `NSURLHandle` 的 https 需要 GnuTLS，會回報錯誤。
- libcurl 的 TLS：Windows 使用 Schannel（系統元件），Linux 使用系統的 OpenSSL，不建置 GnuTLS。
- 上游問題的修正，均在建置目錄的副本或建置參數上進行，不修改下載的原始碼：
  - gnustep-base 1.32 的 `GSXML.m` 在沒有 libxslt 時仍呼叫 `xsltFreeStylesheet`，只開 `LIBXML2` 會編不過；副本與上游 master 一樣在沒有 libxslt 時不呼叫（`_xslt` 不會被設定），以 `#line` 保留原始行號。
  - MinGW：gnustep-make 以 `--export-all-symbols` 連結 DLL 與 bundle，部分標頭函式（例如 `GNUstep.h` 的 `GS_FOR_IN` 在 MinGW 呼叫的 `GSEnumerationMutation`）沒有 `GS_EXPORT`；共享的 gnustep-base、gnustep-gui 與 gnustep-back 照樣以 `--export-all-symbols` 連結（gnustep-base 以 `--exclude-libs,libffi.a` 不匯出內建的 libffi）。
  - libxslt 的 `libxslt.h` 在非 MinGW 的 Windows 包含 `<win32config.h>`，而 clang 的 GNU 風格命令列讓 CMake 的 `MSVC` 為假、不加入該目錄；MSVC 目標建置時補上 `-I`。
  - libpng 1.6.44 只為非 Windows 目標寫出 `.pc`，卻在宿主不是 Windows 時安裝它們，交叉建置失敗；以 `SKIP_INSTALL_FILES=ON` 不安裝 `.pc` 與 man page。
  - zlib、libxml2、libcurl、libtiff 在 Windows 編譯資源檔：MSVC 目標直接用 `llvm-rc`，MinGW 目標透過 `<WORK_DIR>\build\<triple>\bin\<triple>-windres` 這個連結以 windres 模式呼叫它。
  - libdispatch：如 tools-windows-msvc（MIT）的做法，副本改為使用 libobjc2 的 blocks 執行期（上游會另建一份 BlocksRuntime，使程式有兩套 blocks 執行期），並套用其兩項 Windows 修正；Windows 程式庫名稱改為小寫（`AdvAPI32` 等只在不分大小寫的檔案系統找得到，Windows SDK 的實際檔名是 `advapi32.lib`）；靜態 libdispatch 另記錄 `ole32`（`CoInitializeEx`，DLL 從 CMake 預設的 Windows 程式庫取得）。
  - gnustep-gui 0.33 在 MSVC 目標編不過，上游 master 已修正：`NSDataLinkManager.m` 未檢查 `HAVE_UNISTD_H` 就包含 `<unistd.h>`；`NSDatePickerCell.m` 使用的 `M_PI` 在 UCRT 的 `<math.h>` 需要 `_USE_MATH_DEFINES`。MSVC 目標以副本套用 master 的修正（`#line` 保留原始檔名與行號）。
  - gnustep-gui 的 `GSFontAssetDownloader.h` 以 gnustep-base 的 `GS_EXPORT_CLASS`（在 gnustep-base 以外是 dllimport）標示類別，其他 gui 標頭都用 `APPKIT_EXPORT_CLASS`，因此 Windows 的 gnustep-gui DLL 沒有匯出這個類別（開啟 assertion 的 clang 會中止）；上游 master 仍是如此。建置與安裝都改用改為 `APPKIT_EXPORT_CLASS` 的副本，ELF 上兩者都是空的，結果不變。
  - libdispatch 在非 MSVC 目標以 `-Werror` 建置，`queue.c` 有只寫入不讀取的全域變數，本工具鏈的 clang 會以 `-Wunused-but-set-global` 報錯（clang 20 沒有這個警告）；編譯器支援這個警告時加 `-Wno-error=unused-but-set-global`。
  - gnustep-corebase 的 `CFRuntime.c` 在 MSVC 目標定義只呼叫 `CFInitialize`（本身已是 constructor）的 `DllMain`；靜態庫與 gnustep-base 一起 whole-archive 連結時重複定義，MSVC 靜態建置以副本去掉它。
- gnustep-corebase 的標頭全部安裝到 `include\<triple>\CoreFoundation`：gnustep-base 的 `Foundation.h`、`NSRunLoop.h` 以 `__has_include` 判斷是否包含 CoreFoundation，放在共用的 `include` 會讓沒有建置 corebase 的目標也包含它。
- 關閉先前開啟過的開關時，已安裝的檔案不會自動刪除。關閉 `COREBASE` 後請刪除 `include\<triple>\CoreFoundation`，否則 gnustep-base 的標頭仍會找到並包含它。
- 授權：gnustep-corebase、gnustep-gui、gnustep-back 為 LGPL，靜態連結時的義務同 gnustep-base；但 gnustep-gui 內的 `GSIconManager.m`（`NSApplication`、`NSWindow`、`NSDockTile` 使用，上游也把它編進程式庫）檔頭是 GPL 3 以上，因此散發連結 gnustep-gui 的程式（共享或靜態）時，可能須依 GPL 3 處理；這是上游授權本身的不一致，GPL 3 全文已安裝在 `share\GNUstep\licenses\gnustep-gui\COPYING`；工具程式 `gdnc`（GPL 2 以上）、`gpbs`、`make_services`（GPL 3 以上）是 GPL，散發時需提供原始碼。其餘依賴為 MIT、zlib、curl、libtiff、PNG、Apache 2.0 等寬鬆授權；各元件的授權文字都安裝在 `share\GNUstep\licenses`。
- 不提供的依賴：GnuTLS 只能以 autotools 建置，並帶入 LGPL 3／GPL 的 nettle、GMP 等依賴，與不使用 autotools 的要求衝突（TLS 由 libcurl 的 Schannel／OpenSSL 提供）；opal（CoreGraphics）與 quartzcore 上游已多年沒有維護、依賴 cairo 與 OpenGL，評估後不建議納入。

測試結果（本 fork 的 clang 交叉建置）：

| 目標 | 建置 | 執行 |
|---|---|---|
| Linux x86_64 | 全部開關，共享與靜態 | Xvfb 上 x11 + cairo 繪製視窗並輸出 PNG、pasteboard（`gpbs`）、XML/XPath、XSLT、gzip、`NSOperationQueue`、libdispatch、corebase、`NSURLSession` 讀取 `file://`；`headless` 共享與靜態 |
| MinGW x86_64 | 全部開關（corebase、libdispatch、libcurl 依上述略過），共享與靜態 | wine：XML/XPath、XSLT、gzip、`NSOperationQueue` 共享與靜態皆正常；GUI 程式可以連結，執行未驗證（見下） |
| MSVC x86_64 | 全部開關，/MD 與 /MT 各自共享與靜態（xwin 的 SDK）；另以 `ICU=OFF` 不含 corebase 重建 | 四種變體的 GUI 程式與使用 corebase、libdispatch 的程式都能連結；wine（無 ICU，故用 `ICU=OFF` 的建置）：XML/XPath、XSLT、gzip、`NSOperationQueue`、libdispatch 四種變體皆正常；corebase 與 GUI 只驗證到連結，`NSURLSession` 卡在下述 wine 的 mailslot 問題 |

- GUI 程式與 `NSURLSession` 在 Windows 的執行未能驗證：wine 9.0 對 mailslot 的重疊式 `ReadFile` 不會返回，`NSMessagePort`（gnustep-base 在 Windows 的 distributed objects 傳輸）因此卡住，`gdnc`、`gpbs` 無法回應，GUI 程式啟動時回報 `unable to contact GDNC server`；`[NSURLSession sharedSession]` 也停在同一個 `ReadFile`。這是 wine 的限制，需在實際的 Windows 上確認。
- wine 9.0 以 `ntdll` 展開堆疊時，返回位址若剛好是 `jmp` 到自己（`while (1);`），會一直停在該處；純 C 的 `RaiseException` 也會重現。`+[NSException raise:format:]` 在呼叫 `raise` 之後就是這種迴圈，因此 MSVC 目標的程式在 wine 用它丟出例外會卡住；`@throw` 與 `-raise` 正常，實際的 Windows 依文件只把跳到函式外的 `jmp` 視為 epilogue，不應受影響（未實測）。
- `aarch64-pc-windows-msvc`：/MT 共享與靜態可以建置，並連結 Objective-C、Objective-C++ 程式；沒有執行過。`i686-pc-windows-msvc`：/MT 共享的基本功能、ARC、例外與 `NSInvocation` 在 wine 正常。i686 MinGW 未測試。
- libcurl 的實際 https 連線未測試。

### gnustep-make 與命令列工具（實驗性）

```cmd
cmake -DPREFIX=D:/Toolchain -DTOOLS=ON -DGNUSTEP_MAKE=ON -P llvm-project/portable-toolchain/gnustep/build-gnustep.cmake
```

- `TOOLS`：gnustep-base 的 `plutil`、`plparse`、`plmerge`、`plget`、`plser`、`pldes`、`pl2link`、`defaults`、`autogsdoc`、`make_strings`、`cvtenc`、`sfparse`、`xmlparse`、`gspath`、`HTMLLinker` 等，安裝在 `bin\<triple>[\mt]`。只在共享建置時建置。
- `GNUSTEP_MAKE`：不執行 `configure`，由 `cmake\gnustep-make.cmake` 直接產生設定檔。上游的 makefile 原樣放在 `share\GNUstep\Makefiles`，每個變體的 `config.make`、`filesystem.make` 等在 `share\GNUstep\Makefiles\<triple>[\mt]`，`gnustep-config`、`gnustep-tests`、`openapp`、`opentool`、`debugapp` 在 `bin\<triple>[\mt]`。
- 變體以 `GNUSTEP_VARIANT` 選擇（`<triple>` 或 `<triple>/mt`），預設是最先安裝的一個，記在 `share\GNUstep\Makefiles\default-variant.conf`，可直接修改。所有路徑都相對於 `GNUSTEP_MAKEFILES`，整個工具鏈可以搬移。
- 專案的中間檔都在同一個 `obj` 目錄。切換 `GNUSTEP_VARIANT` 或 `GNUSTEP_STATIC` 前先執行 `make distclean`，否則 make 會沿用另一個變體（例如 /MD）的目的檔。
- makefile 會把該變體的 `bin\<triple>[\mt]` 加到 `PATH`，所以規則找得到 `pl2link`、`plmerge`。目標是其他系統時（例如在 Linux 建置 Windows 的 `.app`），改用同一個 sysroot 內 Linux 變體的工具，需要一併建置 Linux 目標。`GUI` 與 `GNUSTEP_MAKE` 都開啟時會自動開啟 `TOOLS`。
- `make install` 安裝到 `sysroot\gnustep\Local\<triple>[\mt]`（LOCAL domain），不會改動 SYSTEM domain；clang 會一併搜尋的只有 SYSTEM，LOCAL 的標頭與程式庫由 gnustep-make 加入。
- `make GNUSTEP_STATIC=yes` 以 `-static-libobjc` 連結 sysroot 的靜態庫，專案自己的程式庫也預設改為靜態（`shared=no`）。這個變數是本工具鏈加上的，上游沒有。專案的標頭若在 Windows 使用 `__declspec(dllimport)`，需自行在靜態時關閉。
- `gnustep-tests` 上游需要 bash 4.3 以上；安裝的副本改寫成 POSIX sh 語法，不顯示每個測試的時間。經過修改的 GPL 檔案都在檔頭註明。
- 執行 GNUmakefile 需要 GNU make 相容的 make 和 POSIX shell 及常用工具程式。
- 不安裝 csh 用的 `GNUstep.csh`。
- 授權：gnustep-make 與 `TOOLS` 的程式為 GPL 3 以上（`gdomap`、`gdnc` 為 GPL 2 以上），`GUI` 的 `gopen`、`gclose`、`gcloseall`、`set_show_service` 也是 GPL 3 以上；執行期載入的 bundle 為 LGPL。

```cmd
set GNUSTEP_MAKEFILES=D:/Toolchain/sysroot/gnustep/share/GNUstep/Makefiles
make GNUSTEP_VARIANT=x86_64-pc-windows-msvc
make install
```

### 與上游建置的差異

- 預設只建置 libffi、libobjc2、gnustep-base；gnustep-make 與工具程式（`plmerge` 等）以 `GNUSTEP_MAKE`、`TOOLS` 開啟，gnustep-gui 等見「可選程式庫（實驗性）」。直接使用 clang 時不需要 `gnustep-config`，旗標由 clang 加入。
- 預設不使用選用依賴（libxml2、libxslt、libcurl、zlib、libdispatch 可用開關啟用；GnuTLS、GMP、Avahi 不提供），相當於 `configure --disable-<feature>`：`NSXMLParser` 使用內建剖析器仍可用；XML DOM 與 XSLT、TLS 連線、`NSURLSession` 等需要依賴的功能不提供或在執行期回報不可用。ICU 在 Windows 使用系統的 `icu.dll`（Windows 10 1903 以上，Windows SDK 的 `icu.h`），Linux 預設不用（`build-gnustep.cmake` 的 `-DICU=ON` 可開，需要系統的 libicu 與開發標頭）。不用 ICU 時 `NSDateFormatter` 只支援舊式（`%Y-%m-%d`）格式，Unicode 樣式（例如 `yyyy-MM-dd`）會原樣輸出；`NSRegularExpression`、`NSNumberFormatter` 的本地化、`NSCalendar` 的非公曆等也需要 ICU。
- `config.h` 與 `GSConfig.h` 由 `cmake/gnustep-base-config.cmake` 依 `configure.ac` 的檢查順序產生，已與 Linux 上的 autotools 結果逐項比對，只差在上列選用依賴與路徑。`PTHREAD_GETNAME` 維持上游結果（未定義：`configure.ac` 1.32 的 m4 引號讓該測試永遠失敗）。
- 路徑：`GNUSTEP_TARGET_CONFIG_FILE` 為相對於程式庫的 `./GNUstep.conf`，`GNUstep.conf` 內的路徑相對於該檔，因此整個工具鏈可搬移。
- libobjc2：建置時複製原始碼並修改副本：`objc-visibility.h` 在 `OBJC_STATIC` 時不加 dllimport/dllexport（上游只有 DLL 版）；`safewindows.h` 的 `<Windows.h>` 改為 `<windows.h>`，以便在區分大小寫的檔案系統交叉建置 MinGW。
- 建置 MinGW 時 CMake 沒有 Objective-C 的 Windows-GNU 平台檔，會套用 MSVC 的程式庫命名；`CMakeLists.txt` 在啟用 OBJC 前後保存並還原命名變數。
- 靜態庫以 `-Xclang --dependent-lib=` 在每個物件記錄所需的 Windows 程式庫；ELF 沒有對應機制，改寫 `libgnustep-base.deps`。libffi 一律是靜態庫，連結進 `gnustep-base` DLL 或程式；Linux 的 `libgnustep-base.so` 以 `--exclude-libs,libffi.a` 不匯出 libffi 的符號，避免與系統的 libffi 互相覆蓋。
- 編譯時以 `-ffile-prefix-map` 把原始碼與建置目錄換成 `libffi`、`libobjc2`、`libs-base`、`build`，函式庫內（`__FILE__`、除錯資訊）不含建置機器的路徑。
- CMake 沒有辨識強制指定的 Objective-C 編譯器，MSVC 目標不會傳 `--target`、所有目標也不產生標頭相依檔（改了 `GSConfig.h` 不會重編）；`CMakeLists.txt` 在啟用 OBJC 後沿用 C/C++ 的 `--target` 與 depfile 選項；MSVC 目標的 ASM 也沒有 depfile 選項（libffi 的 `.S` 包含 `fficonfig.h`），同樣沿用 C 的設定。
- MSVC：`GSConfig.h` 的 `<WinSDKVer.h>` 改為 `<winsdkver.h>`（Windows SDK 的實際檔名，以便在區分大小寫的檔案系統交叉建置）；UCRT 沒有 `strtok_r`，`NSHost.m` 以簽名相同的 `strtok_s` 代替。
- libffi：x86 的 `sysv.S` 整個包在 `#ifndef _MSC_VER` 裡（configure 在 MSVC 改用 MASM 語法的 `sysv_intel.S`），MSVC 目標編譯它時加 `-U_MSC_VER`，與 MinGW 一樣由 clang 組譯 GNU 語法；`HAVE_AS_X86_PCREL` 在 COFF 也開啟（configure 的測試在 clang 上通過），否則 x86 的 `.eh_frame` 會參照不存在的 `@rel` 符號。
- gnustep-base：`NSBundle.m` 的 `localizationsMemoFree` 與 `NSKeyValueCoding+Caching.m` 的 `_KVCThreadCacheFree` 是 `FlsAlloc` 的回呼，上游漏標 `GS_WINAPI`（其他同類回呼都有標），x86 的 stdcall 與 cdecl 不符而編不過。建置時複製這兩個檔案補上 `GS_WINAPI`，副本以 `#line` 保留原始檔名與行號。
- 使用者目錄：與上游相同，在家目錄的 `GNUstep` 下（例如 `~/GNUstep/Library`）。本功能較早的測試版曾誤用根目錄的 `/Library`（Windows 為 `%USERPROFILE%\Library`），用過的人可自行把資料移過去。從 cmd 執行 make 而沒有 `HOME` 時，使用 `%USERPROFILE%`（路徑不含空格時）。
- 預設的 C 字串編碼（`defaultCStringEncoding`，影響 `%s`、`stringWithCString:`、`NSLog`）：一律 UTF-8，與 clang 編譯字串常值的編碼相同；上游在 Windows、以及沒有 ICU 的其他系統是 Latin-1（Linux 開啟 ICU 時依上游由語系決定）。可用環境變數 `GNUSTEP_STRING_ENCODING` 改變。Windows 的 `NSLog` 輸出到主控台時直接寫入 Unicode，不受主控台字碼頁影響；輸出到檔案或管線時為 UTF-8。程式名稱改由 Unicode 命令列取得。電腦名稱（`NSHost`、`hostName`）由系統字碼頁轉換，因此可以是中文。
- 非英文的 Windows：沒有 ICU 時，gnustep-base 以在地化的時區名稱（例如「台北標準時間」）到登錄檔尋找時區，語言不一致就找不到，當地時間變成 UTC；副本改用登錄檔中的名稱。
- 字元編碼：gnustep-base 以 iconv 轉換自己沒有對照表的編碼（Big5、GBK、GB18030、Shift-JIS、EUC、Windows-125x 等）。Windows 沒有 iconv，改用 `gnustep\win32-iconv`，以系統的字碼頁（`MultiByteToWideChar`、`WideCharToMultiByte`）轉換，可用的編碼與對照依 Windows 而定（例如沒有 ISO-8859-10、-14）。libxml2 在 Windows 仍沒有 iconv，只能剖析 UTF-8、UTF-16 與 ISO-8859-1 的文件。
- MinGW 共享：gnustep-base 的 `objc_enumerationMutation` 因 libobjc2 標頭的宣告成為弱符號而沒有匯出，for-in 期間修改集合時程式會直接中止；副本去掉弱符號並明確匯出，行為與其他目標相同（丟出例外）。
- `aarch64-pc-windows-msvc`：libffi 的 `ffi.c` 在 `_MSC_VER` 下改用 armasm64 語法檔案裡的兩個函式，副本改用同檔案的 GNU 語法版本。libffi 的 `sysv.S` 在 Windows 沒有展開資訊，例外應該無法穿過 `NSInvocation` 與訊息轉送（依目的檔判斷，沒有實機測試）。
- 32 位元 Windows：`i686-pc-windows-msvc` 可以建置；`i686-w64-windows-gnu` 不支援：libobjc2 的 MinGW 例外處理（`objcxx_eh_mingw.cc`）使用 SEH 的 `PDISPATCHER_CONTEXT`，32 位元 Windows 標頭沒有這個型別，上游 libobjc2 本身就編不過。
- MSVC 靜態：libobjc2 的 `mutation.m` 與 gnustep-base 的 `NSObject.m` 都以弱符號定義 `objc_enumerationMutation`，COFF 的弱符號在 lld-link 會重複定義；靜態 libobjc 改用 `/alternatename` 提供預設實作，gnustep-base 的版本優先。`/alternatename` 使用修飾後的名稱，x86（i686）加上前置底線。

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
  - libc++、OpenMP 的 import library 與 GPU 程式庫：`lib\<triple>`；`-fopenmp` 與 `-l` 會自動搜尋。/MD 用的靜態 libc++ 也在 `lib\<triple>`，/MT 用的在 `lib\<triple>\mt`（見下方 CRT 相容性）。
  - DLL：x86_64 的 `libomp.dll`、`c++.dll` 在 `bin`，其他架構在 `bin\<triple>`。
  - libc++ 標頭：`include\c++\v1` 與各目標的 `include\<triple>\c++\v1`（`__config_site`）。MSVC 與直接編譯 GPU 目標時，clang 不會自動加入，需自行寫 `-nostdinc++ -isystem <prefix>\include\<triple>\c++\v1 -isystem <prefix>\include\c++\v1`。GPU 的 LLVM libc 標頭在 `include\<triple>`，會自動加入。
- GPU 目標的子建置以 `CMAKE_SYSTEM_NAME=Linux` 設定，產出與上游相同的 `.a`/`.o` 檔名。NVPTX 連結成可執行檔需要 CUDA 的 `nvlink`/`ptxas`（`sysroot\cuda`），編譯成 bitcode 則不需要。上游 offload 在 Windows 只有 Level Zero 外掛，沒有 CUDA/AMDGPU 外掛，因此 Windows 主機上無法直接執行 OpenMP offload 程式；裝置端程式庫仍可用於 HIP/CUDA 與交叉編譯。
- Windows 主機上 GPU 子建置的編譯器辨識：CMake 先以 `-c --target=<triple>` 編譯辨識檔，NVPTX 的 `-c` 需要 `-march` 與 `ptxas`，這一步一定失敗，CMake 便退回 clang 的預設目標（`*-windows-msvc`），把 clang 誤認為 MSVC 相容，導致編譯指令缺 `--target`、libc++ 使用 `/std:c++latest`、C++ 標準功能清單為空。`runtimes_targets.cmake` 在 Windows 主機為 GPU 子建置設定 `CMAKE_<LANG>_COMPILER_ARG1=--target=x86_64-unknown-linux-gnu`，只影響這個退回步驟，實際的編譯與連結指令仍會在其後加上 `--target=<triple>`。
- 連結 LLVM libc 的 `libc.bc`/`libm.bc` 時物件很多，clang 會改用回應檔呼叫 `clang-nvlink-wrapper`。原本 clang 以 NVIDIA 工具的 `--options-file` 形式傳遞（且缺 `=`），wrapper 看不懂而失去 `--lto-emit-llvm` 等參數，出現「must pass in an explicit nvptx64 gpu architecture to 'nvlink'」。已移植上游修正（llvm/llvm-project#220249）：wrapper 改用 `@file`，ptxas/fatbinary 改用 `--options-file=`。

### CRT（/MT、/MD、/MTd、/MDd）相容性

`clang` 與 clang-cl 在 MSVC 目標預設都是 /MT（`clang` 可用 `-fms-runtime-lib=static|static_dbg|dll|dll_dbg` 選擇）。各 runtime 的建置方式與可搭配的 CRT：

| Runtime | 建置方式 | /MT | /MTd | /MD | /MDd |
|---|---|---|---|---|---|
| builtins（`clang_rt.builtins.lib`） | `/Zl`，不綁 CRT | 可 | 可 | 可 | 可 |
| OpenMP（`libomp.dll`） | /MD DLL，只有 C API | 可 | 可 | 可 | 可 |
| flang-rt | 上游四種 CRT 各一份，driver 自動選 | 可 | 可 | 可 | 可 |
| libc++ `c++.dll`（`lib\<triple>\c++.lib`） | /MD DLL | 不建議 | 否 | 可 | 不建議 |
| libc++ 靜態（`lib\<triple>\libc++.lib`） | /MD 靜態 | 否 | 否 | 可 | 不建議 |
| libc++ 靜態（`lib\<triple>\mt\libc++.lib`） | /MT 靜態，`mt` multilib | 可 | 不建議 | 否 | 否 |
| ASan（`clang_rt.asan_dynamic.dll` + thunk） | /MT、`/Zl`，依 CRT 選 thunk | 可 | 否（上游限制，會報錯） | 可 | 否（會報錯） |
| UBSan standalone | `/Zl` | 可 | 可 | 可 | 可 |
| profile、fuzzer | 上游強制 /MT，未加 `/Zl` | 可 | 不建議 | 不建議 | 不建議 |

- 「不建議」：可以連結，但會把兩套 CRT 一起連進來（lld-link 不會像 MSVC link 一樣發出 LNK4098），或 exe 與 DLL 各用一個 heap，跨邊界釋放記憶體會出錯。
- libc++ 共三份：/MD 程式連結 `c++.lib` 並附上 `c++.dll`；/MD 程式要靜態連結時連結 `lib\<triple>\libc++.lib`，並加 `-D_LIBCPP_DISABLE_VISIBILITY_ANNOTATIONS`（標頭預設為 DLL 的 dllimport，主建置同時有 DLL 與靜態庫，`__config_site` 只能有一種預設）；/MT 程式加 `-fmultilib-flag=mt`（clang-cl 寫 `/clang:-fmultilib-flag=mt`）或 `/libpath:<prefix>\lib\<triple>\mt`，連結 `libc++.lib`，標頭的 `__config_site` 用 `include\<triple>\mt\c++\v1`（該份已預設關閉 dllimport，不必加巨集）。兩份靜態 `libc++.lib` 檔名相同、CRT 不同：`lib\<triple>\libc++.lib` 以 `_DLL` 編譯、帶 `/DEFAULTLIB:msvcrt`，不可用在 /MT 程式，否則會混用兩套 CRT（fat LTO 的 bitcode 也記錄同樣的 dependent-lib）。
- ASan：thunk 依最後一個 `/MD`、`/MDd`、`/MT`、`/MTd` 決定，`-fms-runtime-lib=` 優先，與編譯時的 CRT 一致；`-fms-runtime-lib=static_dbg`/`dll_dbg` 與 `/MTd`、`/MDd` 一樣會報錯。
- `verify-runtimes.ps1` 會分別以 /MD 與 /MT 連結 libc++、OpenMP 與 ASan。

### LTO 與 fat LTO 物件

MSVC 目標的 builtins 與所有 runtimes 預設以 Full LTO 建置並產生 fat LTO 物件（原生碼 + `.llvm.lto` bitcode）：

- 由 `PORTABLE_RUNTIMES_LTO`（`Full`、`Thin`、`OFF`，預設 `Full`）與 `PORTABLE_RUNTIMES_FAT_LTO`（預設 `ON`）控制，傳給各目標子建置的 `LLVM_ENABLE_LTO` 與 `LLVM_ENABLE_FATLTO`。
- `HandleLLVMOptions.cmake` 的 `LLVM_ENABLE_FATLTO` 現在也支援 Windows 上的 Clang：clang-cl 以 `/clang:-ffat-lto-objects` 編譯，lld-link 連結 DLL（`c++.dll`、`libomp.dll`、ASan DLL 等）時加上 `/fat-lto-objects`，讓 DLL 本身也走 LTO；連結器不是 lld-link（例如 link.exe）時改加 `/LTCG`，link.exe 使用 fat 物件中的原生碼。開啟 fat LTO 時 `LLVM_ENABLE_LTO` 也可以搭配 link.exe。
- compiler-rt（含 builtins）與 flang-rt 原本強制 `-fno-lto`，以便不用 LTO 的程式也能連結。開啟 fat LTO 時改為 `-flto=<mode>` 加 fat LTO 物件，兩種連結都能使用。
- 安裝的靜態庫（`clang_rt.builtins.lib`、`libc++.lib` 等）因此可直接用於一般連結；連結器帶 `/fat-lto-objects`（lld-link）或 `--fat-lto-objects`（ld.lld）時則使用其中的 bitcode 參與 LTO。
- GPU 目標的程式庫本身就是 bitcode（各 runtime 自行加 `-flto`），NVPTX 無法產生原生物件（需要 `ptxas`），所以 GPU 目標不套用 fat LTO。
