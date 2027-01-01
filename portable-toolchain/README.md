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
| Objective-C 的類別庫 | `clang/lib/Driver/ToolChains/ObjCFoundation.cpp`、`ToolChains/GNUstep.cpp`、`ToolChains/Clang.cpp`、`ToolChains/Gnu.cpp`、`ToolChains/MinGW.cpp`、`ToolChains/MSVC.cpp`、`clang/include/clang/Options/Options.td` | 新增 `-fobjc-foundation=gnustep`/`swift`/`none`，從 `<prefix>/sysroot` 取得 Objective-C 的標頭與程式庫；沒有這些 sysroot 時和上游相同。另有 `-static-libobjc`、`-no-gnustep-sysroot`。見下方「Objective-C 的類別庫」 |
| Windows 的 `@finally` | `clang/lib/CodeGen/CGObjCRuntime.cpp` | 上游錯誤修正（取自 llvm/llvm-project#176779）：MSVC 目標的 `@finally` 到外層範圍結束才執行，和 `@catch` 一起用時 clang 會當掉。現在在 `@try` 結束時執行一次，和其他目標相同 |
| GNUstep 2 的空區段 | `clang/lib/CodeGen/CGObjCGNU.cpp` | 上游錯誤修正：COFF 程式沒有任何 selector 時，連結器會丟掉執行期需要的區段；ELF 的常數字串全被最佳化刪除時，會找不到區段的起訖符號。現在固定留一個空項目 |
| GNUstep 2 ivar 位移 | `clang/lib/CodeGen/CGObjCGNU.cpp` | 上游錯誤修正：子類別的 ivar 放在父類別尾端的 padding 時（例如父類別最後是 `char`），位移為負值，上游以無號數建立常數，開啟 assertion 的 clang 會當掉；未開 assertion 的輸出不變 |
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

## Objective-C 的類別庫

clang 可以使用放在 `<prefix>/sysroot` 的 Objective-C 執行期（libobjc2）和 Foundation 類別庫。程式庫另外建置，不在本 repo。

| 選項 | 使用的 sysroot | 類別庫 |
|---|---|---|
| `-fobjc-foundation=gnustep`（預設） | `sysroot/gnustep` | gnustep-base |
| `-fobjc-foundation=swift` | `sysroot/objc-swift` | ObjCFoundation，以 Swift 的 Foundation 為底層 |
| `-fobjc-foundation=none` | 不使用 | 無，和上游相同。`-no-gnustep-sysroot` 是同義寫法 |

同一個程式只能選一種，全部的 Objective-C 檔案都要用同一個選項編譯。

- **支援的目標：** Linux（Hexagon 除外）、Hurd、Managarm、MinGW 和 MSVC。其他目標（例如 FreeBSD、裸機）寫了 `gnustep` 或 `swift` 會報錯，沒寫選項時不使用 sysroot。
- **沒有 sysroot：** 沒寫選項時，行為和上游相同。寫了 `gnustep` 或 `swift` 而找不到程式庫時會報錯。
- **sysroot 沒有目前的目標：** 沒寫選項時警告（`-Wno-gnustep-sysroot` 可關閉）並忽略它；寫了選項時報錯。
- **Darwin 目標：** 使用 Apple 自己的 Foundation，寫 `none` 以外的值會報錯。
- **其他執行期：** 兩種類別庫都需要 `gnustep` 執行期。同時寫了選項和 `-fobjc-runtime=gcc`、`-fno-objc-nonfragile-abi` 或 `-fobjc-abi-version=1` 會報錯；沒寫選項時不使用 sysroot。

用到 sysroot 時，編譯 Objective-C 和 Objective-C++ 會改用 `gnustep-2.2` 執行期（libobjc2 的 ABI）、開啟 blocks，並加入標頭目錄。GNUstep 另外定義 `gnustep-config --objc-flags` 的巨集。

連結時：

- 命令含有 Objective-C 原始檔就自動連結類別庫和 libobjc。只有物件檔時加 `-fobjc-link-runtime`。
- `swift` 的共享連結另外加入 Swift 的 `BlocksRuntime`，libobjc 和程式共用這一份 block 執行期。GNUstep 的 libobjc 已經包含 block 執行期。
- `-static-libobjc` 連結靜態程式庫，非 MSVC 目標的 `-static`、`-static-pie` 也一樣。但 gnustep-base 要用 `dladdr` 找自己的位置，glibc 完全靜態的程式做不到，啟動時會中止，所以 Linux（glibc）請用 `-static-libobjc`。類別要到執行時才查詢，所以會保留靜態庫的全部成員。
- MSVC 目標依 `/MD` 或 `/MT` 選擇目錄。用 `clang` 編譯時預設是 `/MT`，只有 /MD 程式庫的 sysroot（目前的 ObjCFoundation）要加 `-fms-runtime-lib=dll`。
- 不會加入執行時的搜尋路徑。Linux 執行共享連結的程式時，設定 `LD_LIBRARY_PATH`，或連結時加 `-Wl,-rpath,<prefix>/sysroot/<名稱>/lib/<triple>`。Windows 把 DLL 放在程式旁邊或加入 `PATH`。

clang-cl 和上游一樣不開啟 Objective-C 例外。用到 `@try`、`@throw` 的檔案要加 `/EHsc -Xclang -fobjc-exceptions`。

MSVC 目標的 `@finally` 區塊會編譯成另一個函式，因此裡面不能使用 `return`、`break`、`continue`、`goto` 離開區塊，也不能使用外面的 `__block` 變數和結構化綁定，clang 會報錯。其他目標沒有這些限制。`@finally` 內的 `@throw;` 在 Objective-C++ 和 MSVC 重拋最近的例外，和 C++ 的 `throw;` 相同；其他目標的 `.m` 檔案重拋外層 `@catch` 接住的那一個。

sysroot 的目錄配置：

| 位置 | 內容 |
|---|---|
| `include/` | `objc/`、`Foundation/`、`Block.h` |
| `include/<triple>/` | 該目標專用的標頭。`gnustep` 必須有這個目錄，`swift` 可以沒有 |
| `lib/<triple>/` | 該目標的程式庫。MSVC 為 /MD |
| `lib/<triple>/mt/` | MSVC 的 /MT 程式庫 |

`<triple>` 是 clang 顯示的目標名稱（`clang -print-target-triple`）。沒有同名的目錄時，改用常用的寫法：MSVC 為 `<arch>-pc-windows-msvc`，不帶版本；MinGW 為 `<arch>-w64-windows-gnu`；其他把第二段改為 `unknown`。例如 `x86_64-unknown-windows-msvc` 和 `x86_64-pc-windows-msvc19.40` 都使用 `x86_64-pc-windows-msvc`。

| 目標 | 共享 | 靜態 |
|---|---|---|
| Linux 等 | `lib<名稱>.so` | `lib<名稱>.a` |
| MinGW | `lib<名稱>.dll.a` | `lib<名稱>.a` |
| MSVC | `<名稱>.lib` | `lib<名稱>.lib` |

`<名稱>` 是 `objc` 和類別庫的 `gnustep-base` 或 `ObjCFoundation`。`swift` 另有 `BlocksRuntime`，名稱規則相同。類別庫必須定義 `NSLog`，Windows 的 DLL 靠它載入。靜態庫在非 MSVC 目標需要的其他程式庫寫在 `lib<名稱>.deps`，每行一個 `-l` 或 `-L`。

## NASM / YASM 工具

| 名稱 | 實作 | 說明 |
|---|---|---|
| `nasm` | `llvm-nasm`（新） | NASM 3.02 命令列：`-f bin/ith/srec/elf32/elf64/elfx32/win32/win64/macho32/macho64`（含 `elf`、`win`、`macho` 別名）、`-o`、`-D`/`-U`/`-I`/`-P`、`--before`/`--pragma`/`--bits`、`-E`、`-M`/`-MF`/`-MD`/`-MT`/`-MQ`/`-MP`/`-MW`、`-X gnu/vc`、`-s`、`-Z`、`-@` 回應檔、`NASMENV`；預設輸出檔名與錯誤訊息比照原版。`-f bin`/`ith`/`srec` 依 NASM 的規則排列 section（`org`、`start=`、`vstart=`、`align=`、`valign=`、`follows=`、`vfollows=`、`section.NAME.start`）並寫出 `[map]` 檔，輸出與 NASM 3.02 位元組一致。`aout`、`coff`、`obj`、`as86`、`ieee`、`dbg` 不支援；`-l`、`-g`、`-F` 警告後忽略 |
| `yasm` | `llvm-nasm`（以 yasm 名稱執行） | YASM 1.3.0 命令列：`-f`（含 `x64`）、`-m amd64/x32`、`-p nasm/gas`、`-r nasm/raw`（`-p gas` 時另有 `cpp`，呼叫 PATH 上的 `cpp` 或同目錄的 `clang`）、`-e`、`-M`、`-w`、`-E`；預先定義 `__YASM_*__` 巨集，win64 接受 `[proc_frame]` 等 SEH 指令與 yasm 的 win64 巨集。`-r raw` 仍會做 NASM 前置處理；`-p tasm`、`-f dosexe/rdf/xdf` 不支援 |
| `ndisasm` | `llvm-ndisasm`（新） | NDISASM 相容的反組譯器：`-b 16/32/64`、`-u`、`-o`、`-e`、`-s`、`-k`、`-a`/`-i`、`-p`、`-r` |

post-install 以一般 hardlink 建立 `nasm.exe`、`yasm.exe`、`ndisasm.exe`。`llvm-nasm` 依自己的名稱（結尾為 `yasm`）切換成 YASM 命令列；測試或其他名稱可在第一個參數用 `--yasm-cli`。

## make、shell 與工具程式（`llvm-posix-utils`，實驗性）

`llvm-posix-utils` 是單一執行檔，內含 GNU make 相容的 make、POSIX shell 和 make 常用的工具程式。`llvm-gmake` 是它的別名，執行 make；Windows 上是同一個檔案的複本，不需要 symlink 權限。執行 GNUmakefile 時不需要 bash、MSYS2、Cygwin 或 busybox。它與 `llvm-nmake` 一樣是本 fork 依文件重新撰寫的程式，授權與 LLVM 相同。post-install 不為它建立 `make`、`sh` 等名稱。

```cmd
llvm-gmake -j8
llvm-gmake install prefix=D:/out
llvm-posix-utils sed -n 1,5p file.txt
```

`llvm-posix-utils` 的第一個參數是工具名稱，`llvm-posix-utils make` 等於 `llvm-gmake`。沒有寫工具名稱時只列出用法並傳回 2，不會執行 make。只安裝主程式而沒有別名 `llvm-gmake` 時，`$(MAKE)` 是含有空格的 `llvm-posix-utils make`，makefile 把它寫成加引號的 `"$(MAKE)"` 會找不到程式。一起安裝別名就沒有這個問題。

- **make**：POSIX 2024 與 GNU make 4.x 的 makefile 語法，包含條件式、`define`/`eval`/`call`/`foreach`/`let`、pattern 與 static pattern 規則、`::` 規則、目標專用變數、`.SECONDEXPANSION`、`.ONESHELL`、`VPATH`/`vpath`、grouped target、order-only 相依、`.WAIT`、archive 成員 `lib.a(x.o)`、自動重建 include 的 makefile、`-j` 與 jobserver（子 make 為 GNU make 時也能共用，`--jobserver-style=pipe` 供舊版使用）、`-O`、`-l`、`-L`、`--trace`、`--debug`、`--shuffle`。按 Ctrl-C 或收到 `SIGTERM` 時，等執行中的 recipe 結束，再刪除未完成的目標檔；非 Windows 上再按一次 Ctrl-C 會要求執行中的程式立即結束，仍會刪除。
- **shell**：recipe 與 `$(shell)` 在程式內執行，不必為每一行啟動行程。支援 POSIX sh 的複合指令、函式、here-document、展開、`trap`、背景工作（`&`、`$!`、`wait`、`kill`）、`alias`、`set -e`/`-u`/`-x`/`-C`/`-o pipefail` 等，另支援 `local`。`SHELL` 指向 `sh` 或 `dash` 時用內建 shell；指向 `bash`、`ksh`、`zsh` 時用系統上的，沒有安裝才用內建 shell；指向其他程式（例如 `python3`、`cmd.exe`）時照常執行該程式。用內建 shell 代替 bash 時，`[[ ]]`、陣列等 bash 專用語法會報錯，不會照字面執行。
- **工具程式**：`awk cat cp diff find grep install ln mkdir mv rm sed sort tar tr uname xargs` 等約 50 個，Windows 另有 `cygpath`。`llvm-posix-utils --help` 列出全部；`llvm-gmake --applet NAME` 也能執行其中一個。把執行檔以 `sh.exe` 或工具名稱另存時，依名稱執行。
- **Windows 的路徑**：`C:/x`、`C:\x`、`/c/x`（Git Bash、MSYS2）、`/cygdrive/c/x`、`/mnt/c/x` 可混用，視為同一個檔案。`PATH` 與 `VPATH` 可用 `;` 或 `:` 分隔。執行 Windows 程式時，參數中的 `/c/x`、`-I/c/x`、`--prefix=/c/x` 等轉成 `C:/x`；只在磁碟機與第一層資料夾都存在時才轉換，因此 `cl /c`、`/D/x` 不受影響。`uname -s` 與 Git Bash 相同（`MINGW64_NT-…`）。
- **Windows 的符號連結**：以系統管理員身分執行，或開啟 Windows 10 1703 以後的「開發人員模式」時，`ln -s`、`cp -s`、`cp -P`、`cp -a`、跨磁碟的 `mv` 和 `tar` 建立真正的符號連結。沒有權限或檔案系統不支援時改為複製；連結指向的檔案還不存在時無法複製，會報錯。Windows 的連結分成檔案與目錄兩種，指向還不存在的目錄時，請在結尾加上 `/`，例如 `ln -s later/ link`，否則會建成檔案連結。沒有 `-s` 的 `ln` 一律是硬連結。
- **Windows 的檔名**：有副檔名或資料夾的名稱不分大小寫，`Foo.o` 與 `foo.o` 是同一個目標；`install` 與 `INSTALL` 這類名稱以及 `.c`、`.C` 字尾規則仍區分。GNU make 預設區分大小寫。全形與半形字元不互換。
- **編碼**：一律 UTF-8。makefile 與腳本不是有效的 UTF-8 時才以系統字碼頁（例如 Big5）讀取，也接受有 BOM 的 UTF-16。主控台直接輸出 Unicode。
- **Windows 的執行**：命令列過長時，編譯器、連結器與 archiver（clang、lld、llvm-*、gcc、cl、link 等）改用 response file，其他程式報錯。檔案以 `#!` 開頭時依該行執行，不論副檔名；`.cmd`、`.bat` 交給 `cmd.exe`；同一目錄同時有腳本 `tool` 與 `tool.cmd` 時，`tool` 指前者。程式名稱依序嘗試 `.exe`、`.com`、`.cmd`、`.bat`。`chmod` 只影響唯讀屬性。
- **用 cmd 語法寫的 makefile**：`SHELL` 預設是 POSIX shell，Windows 上也一樣，所以 `if exist`、`copy`、`del` 這類 recipe 要在 makefile 內加上 `SHELL = cmd.exe`。Windows 版 GNU make 找不到 `sh.exe` 時會自動改用 cmd，這裡不會。
- **沒有實作**：`load`、Guile、`--warn` 的細項；shell 沒有工作控制（`jobs`、`fg`、`bg`）與 bash 專用語法；`grep` 沒有 `-P`。Windows 沒有系統負載，`-l` 只顯示警告。不支援的選項、函式與指令一律報錯，不會略過。
- **`configure` 腳本**會在 `PATH` 中逐一尋找工具程式檔案，因此需要另建一個目錄，把 `llvm-posix-utils.exe` 以 `sh.exe`、`sed.exe` 等名稱建立 hardlink。不要把這個目錄永久加入 `PATH`：CMake 的 MinGW Makefiles 產生器與 GNU make 找到 `sh.exe` 時會改變行為。
- 從 Git Bash 執行 `llvm-gmake prefix=/usr` 時，Git Bash 會先把 `/usr` 改成它自己的安裝路徑。需要保留原值時，在前面加上 `MSYS_NO_PATHCONV=1`。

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
