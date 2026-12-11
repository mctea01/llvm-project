# llvm-armasm64：手動編譯、手動測試與一致性比對

這個資料夾讓你不必完整重編譯 LLVM，就能：

1. 只編譯 `llvm-armasm64` 和它的測試要用的幾個工具（`build-armasm64.ps1`）。
2. 手動試用 `llvm-armasm64`，用 `llvm-readobj`、`llvm-objdump` 看結果。
3. 把同一批 `.asm` 交給 `llvm-armasm64` 和 Microsoft `armasm64.exe`，比對兩邊的目的檔（`compare.ps1`）。

不需要 ARM 裝置，x64 Windows 就能跑。

## 需要的東西

- CMake、Ninja、Python 3（編譯 LLVM 本來就要）
- C++ 編譯器：Visual Studio 的 `cl`，或 portable toolchain 的 `clang-cl`
- 比對時：Visual Studio 的「MSVC ARM64 build tools」，裡面有 `armasm64.exe`
- SDK 案例（`08-sdk`、`09-sdk-arm64ec`）：已安裝的 Windows SDK（`kxarm64.h`）和 `clang` 或 `cl`。SDK 標頭有自己的授權，不要放進這個 repo；腳本會直接用 `C:\Program Files (x86)\Windows Kits\10\Include` 裡的那份。

## 只編譯 llvm-armasm64

在 `D:\source` 這類放 `llvm-project` 的目錄執行：

```powershell
pwsh -File llvm-project\portable-toolchain\tests\armasm64-compare\build-armasm64.ps1
```

建置目錄預設是目前目錄下的 `build-armasm`，只設定 AArch64 目標。第一次要幾分鐘，之後改了程式只重編改到的部分，再跑一次同一行就好。

- `-Test`：多編測試工具並跑 lit 測試（`llvm-armasm64`、`llvm-msvc-shim`，加上這次 ARM64EC CodeView 的兩個測試）。
- `-Compiler D:\Toolchain\bin\clang-cl.exe`：指定編譯器；沒給就從 PATH 找 `clang-cl`，再找 `cl`。
- `-Reconfigure`：重新跑 CMake。

沒有開 Developer PowerShell 時，腳本會用 vswhere 找到 Visual Studio 並載入 `vcvars64.bat`。

想自己下指令也可以，效果一樣：

```powershell
cmake -G Ninja -S llvm-project\llvm -B build-armasm -DCMAKE_BUILD_TYPE=Release -DLLVM_ENABLE_ASSERTIONS=ON -DLLVM_TARGETS_TO_BUILD=AArch64 -DLLVM_INCLUDE_BENCHMARKS=OFF -DLLVM_INCLUDE_EXAMPLES=OFF
ninja -C build-armasm llvm-armasm64 llvm-readobj llvm-objdump
ninja -C build-armasm llvm-config FileCheck not count yaml2obj llvm-objcopy llvm-dwarfdump llvm-pdbutil llvm-msvc-shim
py -3 build-armasm\bin\llvm-lit.py -sv llvm-project\llvm\test\tools\llvm-armasm64
```

## 手動測試

```powershell
$b = "build-armasm\bin"
& $b\llvm-armasm64 -nologo -g -list foo.asm -o foo.obj     # 也會寫出 foo.lst
& $b\llvm-objdump -d -r foo.obj                            # 反組譯與重定位
& $b\llvm-readobj --sections --symbols --relocations foo.obj
& $b\llvm-readobj --codeview foo.obj                       # CodeView 行號表
```

和除錯資訊有關的選項：

| 選項 | 作用 |
| --- | --- |
| `-g` | 寫 CodeView（`.debug$S`）：`S_OBJNAME`、`S_COMPILE3`（語言 MASM）、行號表與檔案雜湊。巨集展開出來的指令算在呼叫巨集的那一行 |
| `-gh:SHA1`、`-gh:SHA256` | 檔案雜湊的演算法，預設 SHA256 |
| `-gdwarf` | LLVM 擴充：改寫 DWARF |
| `-list [檔名.lst]` | 寫清單檔，每行原始碼旁列出偏移和產生的位元組；`+` 是巨集展開的行，`-` 是 `IF` 為假而略過的行。沒給檔名就用原始檔名加 `.lst` |
| `-sourcelink:檔案` | 目前只檢查檔案存在並警告，還不會寫進目的檔 |

沒有 `-g` 時，和 armasm64 一樣仍會寫一個 `.debug$S`，只含 `S_OBJNAME` 和旗標為 NoDbgInfo 的 `S_COMPILE3`，沒有行號表。

## 和 armasm64 已知的差別

- `EXPORT 符號 [WEAK]` 是錯誤（armasm64 回 A2039）；`IMPORT 符號 [WEAK]` 只警告並忽略。弱參考請用 `IMPORT 符號, WEAK 別名`。
- 沒寫 `ALIGN` 的 `AREA` 對齊 8 位元組。
- 我們接受 `RN`、`DCI` 和巨集參數預設值（`$n=1`），armasm64 不接受，所以比對案例不使用它們。
- armasm64 的 `GET` 不接受數字開頭的檔名。
- armasm64 的 `GET` 檔必須以 `END` 結尾，否則是錯誤。
- `$變數` 代換算術變數時寫成 8 位十六進位數字（例如 `0000000A`），SDK 的 `Temp.` 標籤就是這樣來的。
- 匯出的標籤在 `PROC` 裡面才有函式型別；`PROC` 標籤只有 `-g` 時才有。
- `-g` 時每個 `PROC` 寫 `S_GPROC32` 和 `S_END`，程式碼區段的其他標籤寫 `S_LABEL32`，其他區段的標籤寫 `S_LDATA32`，匯出的寫 `S_GDATA32`；`.debug$T` 有一個無參數、回傳 void 的程序型別（0x1001）。有 `DATA` 屬性的區段裡沒有匯出的標籤不寫記錄，這條規則還待比對確認。
- `-sourcelink` 時 armasm64 寫一筆 0x117E 記錄，內容是指向 `.debug$T` 的型別索引；我們還沒寫。`compare.py` 會把 `.debug$T` 解出來放在報告裡。

## 和 Microsoft armasm64 比對

```powershell
pwsh -File llvm-project\portable-toolchain\tests\armasm64-compare\compare.ps1
```

腳本會用 `build-armasm\bin\llvm-armasm64.exe`（或 `-Llvm` 指定的），並用 vswhere 找 `armasm64.exe`（或 `-Ms` 指定的）。每個案例的每組選項都交給兩邊組譯，再讀回兩個目的檔比較：

- 比的部分：區段名稱與 COMDAT 鍵、屬性、大小、內容位元組、重定位、外部與弱外部符號。區段順序、`@comp.id`、`@feat.00`、`.file` 和區域標籤不比。
- CodeView 另外比：`S_COMPILE3` 的語言與機器、檔案雜湊種類、行號（換算成區段內的偏移後再比）、程序、標籤和資料符號記錄，以及 `.debug$T` 的型別記錄。

結果：

| 狀態 | 意思 |
| --- | --- |
| `PASS` | 一致 |
| `FAIL` | 目的檔不同，或有一邊組譯失敗；看 `案例\N\diff.txt` 和兩邊的 `.log` |
| `CVDIFF` | 目的檔一致，只有 CodeView 不同。`06-sourcelink` 預期是這個，因為我們還不寫 Source Link |
| `SMOKE` | 找不到 `armasm64.exe`，只跑了 `llvm-armasm64` |
| `SKIP` | SDK 案例找不到 SDK 標頭或前置處理器 |

所有輸出都在 `armasm64-compare-out`，並打包成 `armasm64-compare-out.zip`。要傳回來檢查時，傳 `armasm64-compare-out\report.txt` 就夠了：裡面有結果摘要、每個沒通過的案例的記錄與差異，以及微軟目的檔的 CodeView 摘要。裡面每組選項有兩邊的目的檔（`ms\`、`llvm\`）、清單檔、記錄檔、整理後的比對文字（`*.norm.txt`、`*.cv.txt`）和差異（`diff.txt`）。

## 新增案例

在 `cases` 放一個 `.asm`，開頭用註解寫：

```
; ARGS: -g -machine ARM64EC     每行一組選項，沒有就只用預設選項跑一次
; EXPECT: fail                  兩邊都必須拒絕這個檔
; PREPROCESS                    先跑 C 前置處理器（用到 #include "kxarm64.h" 時）
```

選項裡 `{dir}` 會換成案例所在目錄，`{lst}` 會換成清單檔的路徑。
