# 用 clang-cl、PGO 與 ThinLTO 建置正式版

[English](PGO.md) · [移植指南](GAME_PORTING.md) · [跨裝置效能](CROSS_DEVICE_OPTIMIZATION.zh-TW.md) ·
[回歸測試](REGRESSION_TESTING.zh-TW.md)

以本基底製作的移植，正式版的 runtime 都用 clang-cl 和 lld-link（LLVM 23.1.5）編譯，再用遊戲實際執行時錄下的
profile 最佳化（profile-guided optimisation，PGO）。本文說明怎麼替你的移植做同樣的事：要裝什麼、怎麼建置、怎麼
設計訓練、怎麼檢查結果、什麼時候要重新訓練。基底沒辦法替你附上 profile：一份 profile 只描述一款遊戲、它的一個
建置版本和一個 LLVM 版本。

目錄：[1 為什麼](#1-為什麼做什麼時候值得做) · [2 準備](#2-準備) · [3 建置](#3-建置樹與指令) ·
[4 工作量](#4-設計訓練工作量) · [5 訓練](#5-訓練合併與看收據) · [6 驗證](#6-用-profile-建置並驗證) ·
[7 重訓](#7-什麼時候要重訓) · [8 ThinLTO](#8-thinlto) · [9 問題](#9-常見問題與原因) · [10 清單](#10-檢查清單)

## 1. 為什麼做、什麼時候值得做

PS2Recomp 把每條客體指令展開成幾個小的 C++ 操作：暫存器搬移、位址判斷、呼叫記憶體、排程器和 VU／GS 橋接。執行速度
主要取決於編譯器的決定：`PS2Runtime::isSpecialAddress`、記憶體存取這類小函式有沒有內聯進生成函式、生成函式的堆疊
框有多大、每個分支哪一邊排成直落。PGO 把遊戲實際跑出來的次數交給編譯器，熱路徑因此被內聯並排在一起，冷路徑
（記憶體慢路徑、例外、診斷）則移開。

以本基底製作的移植實測（各自的場景與電腦，宣稱任何數字之前請量你自己的遊戲）：

| 移植 | 建置 | 結果 |
| --- | --- | --- |
| 超人力霸王 Fighting Evolution Rebirth | clang-cl，再加 PGO（4 段工作量） | 遊戲執行緒 CPU 43.3% → 28.1%（−35%）：只換 clang −20%，PGO 再 −19%；EXE 小 23% |
| 鬼武者 3 | clang-cl、加 PGO、再加 ThinLTO | 戰鬥中遊戲執行緒 CPU 51.4% → 36.3%（累計 −9% / −22% / −29%）；限 0.6 顆邏輯核心時，遊戲自己的幀率 29.3 → 36.9 |
| 新鬼武者 Dawn of Dreams | clang-cl + PGO，另加生成碼 `/GS-` 與原生改寫 | 戰鬥中遊戲執行緒 CPU −36%（編譯器的貢獻沒有另外量） |

三者都依 [§6](#6-用-profile-建置並驗證) 的 A/B 規範量測：兩個建置同時跑在不重疊的 CPU 組上，互換，四組。

值得做的時候：移植的功能已經完成，而且較慢的電腦上限制幀率的是遊戲執行緒（EE）。還不值得做的時候：移植每天都在改
（熱程式碼每改一次就要重訓，§7）。顯卡或 GS 外掛是瓶頸時效果也很小（`pcsx2gs.dll` 是獨立的 DLL，不在 profile 裡）。
只換 clang-cl、不做 PGO 是安全的第一步，不需要訓練。

## 2. 準備

- **LLVM 23.1.5** 官方 Windows 套件：`python tools/fetch_llvm.py` 從 LLVM 的 GitHub release 下載，核對大小與
  SHA-256，只把建置需要的部分（約 260 MB）解壓到 `third_party\_llvm\`。`build_all.ps1` 和 `tools/pgo/pgo_train.py`
  會自己找到；放在別處就用 `-LlvmDir`／`--llvm-dir` 或 `PS2X_LLVM_DIR` 指定。不要用 LLVM 安裝程式或 winget（可能要求
  系統管理員權限），也不要指望 Visual Studio 附的 `VC\Tools\Llvm`（可能沒有 clang-cl）。其他 LLVM 版本也能建置，但
  profile 只能給寫出它的那個 LLVM 版本使用。
- **Visual Studio 2022**，含 C++ x64 工具與它附的 CMake（內含 Ninja）。`build_all.ps1` 會自己匯入 `vcvars64` 環境；
  clang-cl 使用 MSVC 的標頭檔與函式庫。
- **Python 3.9 以上**（讀 `.toml` 工作量檔要 3.11 以上；較舊的 Python 可以用同樣欄位的 `.json`）。
- **空間與時間**：儀器化 EXE 約是正式版的 3 倍（某移植是 164 MB 對 51 MB），每段訓練寫出 30–55 MB，合併後的
  profile 45–80 MB；整個移植的儀器化或最佳化建置，各花一次正常全量建置的時間（上述移植在 12 執行緒下約 4–7 分鐘）。

`kzvu.lib`（microVU）和 `pcsx2gs.dll` 仍用 MSVC 建置。lld-link 連結 MSVC 編的 `kzvu.lib` 沒有問題。

## 3. 建置樹與指令

`build_all.ps1` 把每種建置放在各自的資料夾，切換時不必全部重編：

| 指令（`powershell -NoProfile -ExecutionPolicy Bypass -File build_all.ps1 -Part ps2recomp ...`） | 資料夾 |
| --- | --- |
| `-Toolchain clang`（預設，與不加選項相同） | `build\clang\ps2recomp` |
| `-Toolchain clang -Pgo generate`（儀器化的訓練版） | `build\clang-pgogen\ps2recomp` |
| `-Toolchain clang -Pgo use -PgoProfile <merged.profdata>` | `build\clang-pgo\ps2recomp` |
| 上面任一個 clang 建置加 `-Lto runtime` 或 `-Lto all`（§8） | `...-lto-runtime`、`...-lto-all` |
| `-Toolchain msvc`：Visual Studio 產生器，不支援 PGO 與 ThinLTO | `build\ps2recomp` |

clang 建置用 Ninja，不設 `CMAKE_BUILD_TYPE`，旗標是 `/O2 /DNDEBUG -msse4.1 -Wno-everything`，和各移植的正式版相同。
`-msse4.1` 一定要有：MSVC 不加 `/arch` 也接受 SSE4.1 intrinsic，clang 則要開啟對應的目標功能，而 SSE4.1 正是 runtime
的 CPU 基準。每種建置都跑和 MSVC 相同的測試閘門（`ps2x_tests`、IOP 測試、GS 快取測試）。

### 3.1 不用遊戲先走一遍完整流程

步驟和真正的移植相同，只是用測試程式 `ps2x_tests` 代替遊戲（`ps2x-tests` 工作流程的 `clang-pgo` 任務跑的就是這一套）：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File fetch_deps.ps1        # 每個 clone 一次
python tools/fetch_llvm.py                                                # 一次
powershell -NoProfile -ExecutionPolicy Bypass -File build_all.ps1 -Part kzvu  # 一次
powershell -NoProfile -ExecutionPolicy Bypass -File build_all.ps1 -Part ps2recomp -Toolchain clang -Pgo generate -NoTests
python tools/pgo/pgo_train.py run --workloads examples/pgo/ci_ps2x_tests.toml --out build/pgo-selftest
python tools/pgo/pgo_train.py merge --out build/pgo-selftest
python tools/pgo/pgo_train.py report --profdata build/pgo-selftest/merged.profdata
powershell -NoProfile -ExecutionPolicy Bypass -File build_all.ps1 -Part ps2recomp -Toolchain clang -Pgo use -PgoProfile build/pgo-selftest/merged.profdata
```

`run` 這一步會印出 `ok: exit 24 ...`（24 是已列名的已知測試失敗數，這裡是正常的）；最後一步先印 `PGO check` 摘要，
再印平常的測試結果。這份 profile 訓練的是單元測試，不是遊戲，不要拿去做別的事。

### 3.2 自己寫 CMake 的移植

如果你的移植不透過 `build_all.ps1`，而是自己設定 PS2Recomp，就設同樣的快取選項。基底早於 2026-12-08 的移植，要先拿到基底的 PS2Recomp 修改（`cmake/PS2XClangRelease.cmake`、`ps2_pgo`、`ps2_exit_after`）：照 [SYNC_TO_PORT.zh-TW.md](SYNC_TO_PORT.zh-TW.md) §2.3 的做法帶進來，不要直接套補丁檔。

```bat
cmake -S <PS2Recomp> -B build\clang-pgo -G Ninja -DCMAKE_BUILD_TYPE= ^
  -DCMAKE_C_COMPILER=<LLVM>/bin/clang-cl.exe -DCMAKE_CXX_COMPILER=<LLVM>/bin/clang-cl.exe ^
  -DCMAKE_LINKER=<LLVM>/bin/lld-link.exe -DCMAKE_AR=<LLVM>/bin/llvm-lib.exe -DCMAKE_RC_COMPILER=<LLVM>/bin/llvm-rc.exe ^
  "-DCMAKE_CXX_FLAGS=/DWIN32 /D_WINDOWS /EHsc /bigobj /utf-8 /O2 /DNDEBUG -Wno-everything" ^
  "-DCMAKE_C_FLAGS=/DWIN32 /D_WINDOWS /utf-8 /O2 /DNDEBUG -Wno-everything" ^
  -DPS2X_PGO=USE -DPS2X_PGO_PROFILE=C:/path/merged.profdata -DPS2X_LTO=OFF  ...你的其他選項
```

在 Visual Studio x64 開發人員命令提示字元裡執行（或先執行 `vcvars64.bat`）。`cmake/PS2XClangRelease.cmake` 會加上
`-msse4.1`、儀器化與 profile runtime（`PS2X_PGO=GENERATE`）、profile 與它的兩個診斷（`USE`），以及 ThinLTO
（`PS2X_LTO`）。只有 profile 的內容改變時，Ninja 察覺不到：每份新 profile 都換一個新檔名（`build_all.ps1` 傳入的是以
內容雜湊命名的副本，所以新 profile 會全部重編，同一份則什麼都不重編）。

### 3.3 runner 必須寫出 profile

LLVM 的 profile runtime 在 `atexit` 處理程式裡寫出 `.profraw`，而 `std::_Exit`、`quick_exit`、`TerminateProcess`
都會跳過它。本儲存庫的 runner 以 `std::_Exit` 結束，所以每條結束路徑都先呼叫 `ps2x::pgoFlush()`（`ps2_pgo.h`）。
你的移植若有自己的 `main`，每條正常結束的路徑也要這樣做：

```cpp
#include "ps2_pgo.h"
...
    runtime.run();                 // PS2_EXIT_AFTER_*、關閉視窗或遊戲結束後返回
    ps2x::pgoFlush();              // 不是 -Pgo generate 建置時什麼都不做，回傳 false
    std::_Exit(0);
```

崩潰處理程式不寫 profile：崩潰的訓練不算數。

## 4. 設計訓練工作量

PGO 的效果大小取決於這一步。一段工作量就是儀器化版本的一次執行：玩遊戲的某一部分，然後自己結束。最佳化版本依所有
執行的總和調整；工作量沒跑到的程式碼會被當成冷程式碼編譯。

- **涵蓋玩家花時間的地方**：選單與影片（IPU／MPEG 解碼）、一般遊玩（走動、鏡頭、讀取區域）、最重的場景（戰鬥、
  特效、大量模型）、記憶卡存檔。一般是 4–6 段，每段 1–3 分鐘。
- **輸入要能重現**：`PS2_PAD_SCRIPT="秒:按鍵[:ms];..."`、為這次訓練準備的記憶卡或存檔，以及你的移植用來從指定位置開始
  的測試開關。`tools/explore_capture.py` 可以幫忙找出可重現的路線。每段都要檢查擷取的畫面（`PS2_FRAME_CAPTURE_DIR`）：
  儀器化版本跑得比較慢，照正式版時間寫的腳本可能錯過選單。
- **每段自己結束**：`PS2_EXIT_AFTER_SECONDS=<主機秒數>` 或 `PS2_EXIT_AFTER_FIELDS=<客體 VBlank 場數>`。場數量的是遊戲
  時間，所以在儀器化版本跟不上時比秒數穩定。被強制結束的執行不會留下 profile。（`DOD_TEST_EXIT_AFTER`／
  `PS2_TEST_EXIT_AFTER` 是另一回事：它只在 DoD 參考 runner 裡，從新遊戲開始計時。）
- **用正式版設定**：渲染器、選項、`game.ini` 都和正式版相同，不開診斷開關（追蹤、傾印、日誌都會改變哪些程式碼是熱的）。
  內部解析度用原生（`gs_scale 1`）沒關係：GS 外掛不在 profile 裡。
- **權重**依遊玩時間給：`weight = 2` 的工作量在合併時算兩次。

兩個移植的訓練組合，供比較：

| 移植 | 工作量 | 理由 |
| --- | --- | --- |
| 新鬼武者 Dawn of Dreams | 戰鬥房間裡的戰鬥（按鍵腳本連續攻擊）、一段高畫質劇情影片、新遊戲開場、在一般房間走動 | 戰鬥和走動是玩家花時間的地方；影片涵蓋 IPU 路徑；開場涵蓋劇情事件與讀取 |
| 超人力霸王 Fighting Evolution Rebirth | 開機、注意事項、開場影片與主選單；選項與記憶卡格式化／存檔；劇情第 1 集（事件場景與 3D 戰鬥）；VS CPU 戰鬥 | 玩家會用到的每個模式，包括記憶卡程式，戰鬥是最重的部分 |

工作量檔（`examples/pgo/pgo_workloads.example.toml` 是附註解的範本）：

| 欄位 | 意義 |
| --- | --- |
| `[train] exe` | 你的移植的 `-Pgo generate` 建置（路徑相對於工作量檔） |
| `[train] cwd`、`args`、`env` | 每段執行的工作資料夾（預設是 EXE 所在處）、參數與環境變數 |
| `[train] timeout_margin` | 在 `exit_after_seconds` 之外再等幾秒才強制結束（預設 60） |
| `[train] min_workloads` | 可用的執行少於這個數，`merge` 就拒絕產生 profile |
| `[train] clear_env_prefixes` | 先移除這些前綴的繼承變數（預設 `PS2_`、`DOD_`）：你殼層裡的開關不會滲進來 |
| `[[workload]] id`、`description` | 名稱（用於檔名）與這段玩什麼 |
| `exit_after_seconds`／`exit_after_fields` | 停止條件（除非 `require_exit_after = false`，否則必須有一個） |
| `timeout` | 覆寫強制結束的逾時 |
| `weight` | 合併權重，正整數（預設 1） |
| `args`、`env`、`cwd` | 對這段工作量附加／覆寫 `[train]` 的設定 |

參數與環境變數值裡的 `{run_dir}` 會展開成這次執行自己的資料夾（`<out>\runs\<id>`）：把存檔、記憶卡、著色器快取和
擷取都指到那裡，訓練就不會動到真正的檔案。

## 5. 訓練、合併與看收據

```powershell
python tools/pgo/pgo_train.py run   --workloads my_workloads.toml --out pgo-train
python tools/pgo/pgo_train.py merge --out pgo-train
python tools/pgo/pgo_train.py report --profdata pgo-train/merged.profdata --topn 30
```

`run` 會拒絕沒有儀器化計數器的 EXE（一般建置或 `-Pgo use` 建置）。每段工作量執行時不開主控台視窗（設了
`PS2_WINDOW_UNFOCUSED=1`，遊戲視窗開啟時也不會搶焦點），日誌在 `pgo-train\runs\<id>\`，profile 在
`pgo-train\profraw\`。`--only id,id` 只重跑其中幾段並保留其他段；`--dry-run` 印出每段的指令與環境。所有結果都記在
`pgo-train\pgo-train-receipt.json`：

| 收據欄位 | 意義，以及不對時怎麼處理 |
| --- | --- |
| `ok`、`problems` | 失敗的工作量會寫明原因；重跑之前 `merge` 不會繼續（或用 `--allow-partial`） |
| `exit_after` | runtime 印出的 `[run] exit-after: ... reached, stopping cleanly`。缺少時：這次執行崩潰或遊戲提早結束，看 `stderr.log` |
| `timed_out` | 逾時被強制結束：沒有 profile。加大 `timeout`，或找出為什麼沒停 |
| `pgo_flush_line` | runner 印出了 `[pgo] training profile written`。缺少但有 profile：profile 是 `atexit` 寫出的，沒問題；缺少又沒有 profile：runner 沒有呼叫 `ps2x::pgoFlush()`（§3.3） |
| `profraw_bytes` | 0 或沒有檔案：不是儀器化建置，或 `LLVM_PROFILE_FILE` 指到無法寫入的地方 |
| `exe_sha256` | 受訓的建置：和 profile 一起保存 |

`merge` 寫出 `merged.profdata`、`merged-summary.txt`，並把 LLVM 版本和 profile 的雜湊記進收據。`report` 列出最熱的
函式（已還原名稱）。訓練得好的話，排在前面的是客體生成函式、記憶體輔助函式和 VU／GS 橋接，也就是遊戲一直在做的事。
熱門清單全是開機和選單的程式碼，表示腳本根本沒走到內容。

profile、收據、原始碼提交與 LLVM 版本放在一起，跟著移植保存。不要把 profile 提交到本基底：它只對一款遊戲、一個
建置有效。

## 6. 用 profile 建置並驗證

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File build_all.ps1 -Part ps2recomp -Toolchain clang -Pgo use -PgoProfile pgo-train\merged.profdata
```

建置後，`pgo_train.py check`（`build_all.ps1` 會執行）讀取建置日誌：多少函式和 profile 資料對不上
（`-Wprofile-instr-out-of-date`，這些拿不到 profile），哪些檔案完全沒有資料（`-Wprofile-instr-unprofiled`，訓練從沒
跑到的程式碼，例如 `ps2_recomp` 的反組譯器）。完整建置樹裡有幾個「每個單元一個函式」的不符是正常的：每個額外程式的
`main` 都和受訓程式的 `main` 同名，而 `ps2x::pgoFlush()` 本身在儀器化建置裡的編譯結果也不同。runtime 或生成碼裡大量
不符，就表示 profile 過期了（§7）。

接著把最佳化 EXE 當成新編譯器的產物對待，因為它確實是：

- **機器需求不變**：`python tools/perf/isa_scan.py <exe> out.json`（沒有 BMI／FMA；AVX2 只出現在執行期才選用的程式碼
  裡）、`dumpbin /dependents`（相同的 DLL）、子系統（主控台或視窗）、堆疊保留量（`/STACK`），都要和被取代的建置相同。
- **完整功能驗收**（[REGRESSION_TESTING.zh-TW.md](REGRESSION_TESTING.zh-TW.md)）：換編譯器就是換浮點與最佳化行為，
  只跑冒煙測試不夠。
- **用 A/B 方式量測**，工具是 `tools/perf/ab_cpu.py`：

  ```powershell
  python tools/perf/ab_cpu.py --workloads my_workloads.toml --workload battle --a old\port.exe --b new\port.exe --pairs 4 --sample-at 60 --sample-seconds 30 --out ab-battle
  ```

  - 兩個建置**同時**跑在邏輯 CPU 不重疊的兩半上（Job Object 的親和性會查回確認），同一條路線、同一個解析度，每隔一組
    互換兩半。至少 4 組，機器上不跑其他東西。
  - 兩邊都全速時，比**每個具名執行緒的 CPU%**（先看 `GameThread`）：幀率相同會蓋掉差異。用
    `--cap <邏輯核心數> --cap-at <秒>`（弱機代理）時，比遊戲自己的幀率。
  - 只有走到內容並且乾淨結束的執行才算數（`ab-summary.json` 會把其他的標成無效）。報告每組的數值，不要只給平均。
    先跑一組 A/A（兩邊同一個 EXE），知道雜訊有多大。
  - 目前發布的建置可能早於 `PS2_EXIT_AFTER_*`（2026-12-08 的基底），自己停不下來。用 `--no-exit-after a` 標出那一邊：
    `ab_cpu.py` 會在 `exit_after_seconds` 到了之後從外部停掉它；只要 CPU 取樣窗口完整、窗口內有 `[fps]` 行（卡住的遊戲
    不會印），這次執行就算數。
  - 想知道每一步的貢獻，就保留中間建置（MSVC、無 PGO 的 clang、clang + PGO），兩兩比較。
  - 工作週期限速只是近似較慢的 CPU，不是模擬它。報告裡要寫「代理」。

## 7. 什麼時候要重訓

profile 只符合錄製它時的程式碼。以下情況要重訓：

- 改了 runtime 的熱程式碼、重新產生遊戲的程式碼，或把移植更新到較新的基底（[SYNC_TO_PORT.zh-TW.md](SYNC_TO_PORT.zh-TW.md) §6）；
- 換了 LLVM 版本（舊 profile 讀不了）或編譯旗標；
- 加了舊工作量沒涵蓋的內容。

`pgo_train.py check --build-log <log> [--fail-above <百分比>]` 顯示這次建置編譯的單元裡 profile 過期多少；
`build_all.ps1` 每次 `-Pgo use` 建置後都會印出來。很少用到的程式碼過期幾個百分點影響不大；生成碼或記憶體／排程輔助
函式不符，收益就會失去大半。過期資料不會產生錯誤的程式碼，那些函式只是在沒有 profile 的情況下編譯。

## 8. ThinLTO

`-Lto runtime` 把 `ps2_runtime` 編成 ThinLTO bitcode，讓連結器可以跨檔內聯排程器、記憶體與計時器的輔助函式。
`-Lto all` 對所有目標都這樣做，包括生成碼（某移植：加 PGO 後遊戲執行緒 CPU −22%，PGO + ThinLTO −29%；EXE 從
150 MB 降到 110 MB）。此時最佳化工作移到連結階段：每個邏輯核心一個工作（`PS2X_LTO_JOBS`），記憶體用量大很多；建置
資料夾裡的快取（`lto-cache`）讓大部分沒改的程式碼之後連結得很快。可以和 `-Pgo use` 合用：儀器化作用在原始碼上、
發生在連結期最佳化之前，所以儀器化建置不需要 `-Lto`，同一份 profile 可用於有沒有 LTO 的建置（那個移植就是兩者共用
一份）。MSVC 建置仍用 `PS2X_RUNTIME_LTCG`。

## 9. 常見問題與原因

| 現象 | 原因與處理 |
| --- | --- |
| 所有 `.profraw` 都是 0 位元組或不存在 | runner 以 `std::_Exit` 結束卻沒呼叫 `ps2x::pgoFlush()`（§3.3），或這次執行被強制結束 |
| `PS2X_PGO_GENERATE`／`__LLVM_INSTR_PROFILE_GENERATE` | clang-cl 不定義 `__LLVM_INSTR_PROFILE_GENERATE`；基底在儀器化建置裡定義 `PS2X_PGO_GENERATE=1` |
| clang 拒絕 SSE4.1 intrinsic | 少了 `-msse4.1`（`PS2XClangRelease.cmake` 會加；手動設定時自己加） |
| `CMAKE_BUILD_TYPE=Release` 改變了程式 | `ReleaseMode.cmake` 在單一組態建置時會加正式版旗標。它不再加 `/fp:fast`（要用 `PS2X_ENABLE_FAST_MATH` 開啟），clang-cl 也不再加 `/Qspectre-`，但 `build_all.ps1` 仍和各移植一樣讓建置類型保持空白 |
| 改了原始碼卻沒有過期警告 | `-Wno-everything` 排在 profile 選項後面，或這次修改沒改變控制流程（檢查比對的是控制流程雜湊，這種修改會保留 profile） |
| 換了新 profile 卻沒有變化 | Ninja 沒有重編：給 profile 換新檔名（`build_all.ps1` 會這樣做） |
| `merge` 讀不了 `.profraw` | 建置和 `llvm-profdata` 的 LLVM 版本不同；用同一個套件 |
| `LLVM_PROFILE_FILE` 的樣式 | `%p` 加上行程 ID（每個行程一個檔案，`pgo_train.py` 用這個）；`%m` 把同一個執行檔的多次執行在結束時合併成一個檔案 |
| 訓練時遊戲表現不同 | 儀器化版本較慢：依時間的腳本會跑偏。用 `exit_after_fields`、檢查畫面、選單多給點時間 |
| 混用 MSVC 和 clang 的目的檔 | `kzvu.lib` 沒問題；整個 PS2Recomp 建置樹要用同一個編譯器 |

## 10. 檢查清單

1. `fetch_deps.ps1`、`python tools/fetch_llvm.py`、`build_all.ps1 -Part kzvu` 各跑一次。
2. `build_all.ps1 -Part ps2recomp -Toolchain clang` 通過測試閘門。
3. 你的 runner 在每個 `std::_Exit` 前呼叫 `ps2x::pgoFlush()`。
4. 複製 `examples/pgo/pgo_workloads.example.toml`；每種內容一段工作量，權重依遊玩時間；每段的存檔與快取放在
   `{run_dir}`。
5. `build_all.ps1 ... -Pgo generate`、`pgo_train.py run`：每段都是 `ok`，畫面顯示的是預期的內容。
6. `pgo_train.py merge`，再 `report`：熱門清單是遊戲程式碼。
7. `build_all.ps1 ... -Pgo use -PgoProfile ...`：測試通過，`PGO check` 只有零星的不符。
8. `isa_scan`、DLL 相依、子系統、堆疊保留量不變；完整功能驗收。
9. `ab_cpu.py`：先量 A/A 雜訊，再和目前發布的建置跑 4 組以上互換的 A/B。
10. profile、收據、提交與 LLVM 版本放在一起；熱程式碼改動或基底更新後重訓。
