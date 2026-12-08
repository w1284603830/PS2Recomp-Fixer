# 把移植更新到新版基底

[English](SYNC_TO_PORT.md) · [移植與配置](GAME_PORTING.md) · [正式版建置（PGO）](PGO.zh-TW.md) ·
[回歸測試](REGRESSION_TESTING.zh-TW.md)

以本基底製作的移植，會把基底放在自己的樹裡：可能是一份 git clone，上面疊著移植自己的提交；也可能只是一份檔案複本。本文說明：
- 怎麼把這樣的樹更新到新版基底，又不弄丟移植自己的修改；
- 哪些改動必須重新產生生成碼或全部重編；
- 更新後要檢查什麼。

最後一步一定是重新訓練 PGO：更新前的 profile 已經對不上程式碼了。

## 1. 開始之前

1. **先做快照**：
   - git 移植：提交或 stash 所有本地修改，再打標籤（`git tag before-sync-<日期>`）。
   - 單純的複本：動手前整個資料夾複製一份，或在裡面 `git init` 並把全部內容提交。
   - 已部署的版本也和快照放在一起，最後要拿來比較。
2. **找出移植目前用的基底版本**：git 移植用 `git merge-base HEAD <基底遠端>/main`；單純的複本見 §2.2。
3. **列出移植自己改過的共用檔案**：`git diff <基底提交> --stat`，不看生成碼。
   - 合併前先讀一遍。
   - 和遊戲無關的修改（硬體修正、主機服務、工具）也該回到基底，主動提給上游，下次更新要合併的就少了。
4. **讀一遍基底在那個版本之後改了什麼**：
   - [IMPROVEMENTS.zh-TW.md](../IMPROVEMENTS.zh-TW.md) 之後的各節；
   - `git log --oneline <舊>..<新>`；
   - §5 列出的行為改變。

## 2. 把新基底合進來

### 2.1 git 移植

```sh
git fetch <基底遠端>
git merge <新基底的提交或標籤>       # 移植的歷史是線性、只有自己用時，也可以 git rebase
```

解衝突的原則：
- 遊戲的掛鉤與 profile 數值保留；共用機制以基底為準。
- 同一個函式兩邊都改了：先確認基底是不是已經用另一種寫法包含了移植的修正（見 §1.3），再決定要不要兩邊都留。
- 生成碼（`register_functions.cpp`、`*_functions*`）絕不手動合併，重新產生（§3）。
- `patches/*.diff` 與 `patches/PS2Recomp_upstream_series.txt` 來自基底，用基底的版本。
- 移植自己改了 vendored 的 PS2Recomp 原始碼時，另存成移植自己的補丁檔，不要去改基底的補丁。

### 2.2 單純的複本（不是 git）

先把移植的修改變成一個提交，再照 §2.1 合併：

1. clone 基底，checkout 這份複本當初來自的提交。
   - 不知道是哪個提交，就逐一試候選版本：和複本 `git diff --stat` 差異最小的那個就是。
2. 開一個 `port` 分支，把移植的樹整個複製到 clone 上（保留 clone 的 `.git`），然後提交。這個提交的差異，正好就是移植自己的工作。
3. 在這個分支上 `git merge <新基底>`，再接 §3。

這樣做比直接把新基底的檔案蓋上去花時間，但移植改過的東西不會悄悄消失。

### 2.3 只拿基底的一個改動，不做整個更新

有時移植只想要基底的某一個改動（例如 clang-cl/PGO 的建置方式），不想整個更新。

- **絕不把 `patches/*.diff` 套到移植的樹上。** 它們是零上下文的差異檔（`--unidiff-zero`），是給固定的上游提交用的。行號不同的樹上，`git apply` 會把每個 hunk 放在舊的行號，而且不報錯：可能落在別的 `if` 區塊裡、別的函式中間。
- **改用基底提交帶上下文的差異**，並保留套不上的部分：

  ```sh
  # 在基底的 clone 裡
  git diff -U3 <提交>^ <提交> -- third_party/src/PS2Recomp > change.diff
  # 在移植裡：從包含 PS2Recomp/ 的資料夾執行（-p4 會去掉 a/third_party/src/PS2Recomp/）
  git apply -p4 --directory=PS2Recomp --reject --verbose change.diff
  ```

  - git 移植也可以改用 `git cherry-pick <提交>`，衝突會以一般的合併衝突出現。
  - 移植的檔案若是 CRLF 換行，先把差異會改到的檔案轉成 LF，否則每個 hunk 都會被拒。
  - 移植資料夾若位在另一個 git 儲存庫裡，要從那個儲存庫的最上層執行 `git apply`，並給完整的 `--directory=<路徑>/PS2Recomp`，否則它會不出聲地略過這些檔案。
- **每個回報的 hunk 都要看。**
  - 每個 `.rej` 檔都是找不到上下文的 hunk：手動合併進移植那一版的程式碼，然後刪掉 `.rej`。
  - 「Hunk #2 succeeded at 430 (offset 101 lines)」表示找到了上下文，但位置不同：確認那個位置是對的。
- 接著和完整更新一樣，做 §3 與 §4。

## 3. 重新產生與重新建置

| 基底改了什麼 | 要做什麼 |
|---|---|
| 重編譯器（`third_party/src/PS2Recomp/ps2xRecomp`） | 用移植的 `recomp.toml` 重跑 `ps2_recomp`，再把輸出複製進 runtime（`tools/sync_generated.py`）。舊重編譯器產生的生成碼，可能呼叫已經改過的輔助函式 |
| 生成碼會引用的標頭：`ps2_runtime_macros.h`、`ps2_runtime.h`、`runtime/ps2_memory.h`、`runtime/ps2_address.h` 以及它們引用的檔案 | 從空的建置資料夾全部重編。對最大的生成函式跑 `tools/perf/frame_sizes.py`，和已部署的版本比較（[CROSS_DEVICE_OPTIMIZATION.zh-TW.md](CROSS_DEVICE_OPTIMIZATION.zh-TW.md) §5） |
| 類別布局（例如 `PS2Memory` 在 2026-11 與 2026-12 都加了成員） | 絕不連結用舊標頭編出的目的檔或函式庫：不能有過期的 unity 批次、預編譯標頭，或預先建好的生成碼靜態函式庫 |
| `examples/generic_runner/main.cpp` | 你的 `main.cpp` 若是從它改出來的，就和新範例比對，套用適用的修改。例如 2026-12-08 起，每個 `std::_Exit` 之前都要呼叫 `ps2x::pgoFlush()` |

判斷是哪一種更新：

```sh
git diff --stat <舊>..<新> -- third_party/src/PS2Recomp/ps2xRecomp                 # 重編譯器：重新產生
git diff --stat <舊>..<新> -- third_party/src/PS2Recomp/ps2xRuntime/include        # 標頭：全部重編
```

## 4. 檢查結果

1. 基底自己的閘門：`build_all.ps1 -Part ps2recomp`（預設 clang-cl，或 `-Toolchain msvc`）的 `ps2x_tests` 沒有新失敗，IOP 與 GS 快取測試通過。
2. 移植建置成功，並通過靜態檢查：
   - 對 EXE 與 DLL 跑 `tools/perf/isa_scan.py`：沒有保護的程式碼裡不能有 AVX/AVX2/FMA；
   - `frame_sizes.py`：最大生成函式的堆疊框架不比以前大；
   - 子系統與堆疊大小和以前相同。
3. 移植自己的功能驗收，照 [REGRESSION_TESTING.zh-TW.md](REGRESSION_TESTING.zh-TW.md)：
   - 涵蓋開機、動畫、主要遊戲模式、存檔讀檔，以及以前出過問題的場景；
   - 和已部署的版本比較，不要憑印象；
   - 建置成功、單元測試通過，都不能取代這一步。
4. 環境變數與設定：舊版之後改名的開關，仍可透過 `DOD_`／`PS2_` 別名使用（[GAME_PORTING.md](GAME_PORTING.md) §3）。基底現在要求明確指定的遊戲數值也要檢查（§5）。

## 5. 要留意的行為改變

下面這些改變了基底對每款遊戲的行為。依賴舊行為的移植要檢查一遍。

| 起始 | 改變 | 要檢查什麼 |
|---|---|---|
| 2026-11-27（[IMPROVEMENTS](../IMPROVEMENTS.zh-TW.md) §16） | 特殊位址視窗涵蓋全部四塊 VU 記憶體。生成碼寫 VU1 data 與 VU0 micro 記憶體時，現在會送到 VU，不再寫進主記憶體 | 從 EE 寫 VU1 data 記憶體的遊戲，以前會寫壞 `0x0100C000+` 的 RAM，VU 也收不到。舊移植還是窄視窗：改用基底的 `runtime/ps2_address.h` |
| 2026-11-27（§17） | IRX 映像與 `AllocSysMemory` 共用同一個 IOP 記憶體池 | `AllocSysMemory` 回傳的位址不同了。記錄過 IOP 位址的移植要檢查 |
| 2026-12-07（§20） | MSVC 正式版用 SSE4.1 基準，只有 `PS2X_ENABLE_AVX2` 才開 `/arch:AVX2` | 依賴 AVX2 建置的移植會改用基準 |
| 2026-12-07/08（§29–§32） | `LoadExecPS2`／`ExecPS2` 拒絕沒有重編譯過的 ELF。ROMVER 把韓國序號對應到 `'H'`。CDVDFSV 讀取錯誤會回報 | 多 ELF 的遊戲要註冊 overlay，或宣告可信的 CRC32（`PS2_EXEC_TRUSTED_CRC32`） |
| 2026-12-08（§33） | `build_all.ps1` 預設用 clang-cl 建置 PS2Recomp。`ReleaseMode.cmake` 不再加 `/fp:fast`（要開請設 `PS2X_ENABLE_FAST_MATH`） | 移植自己的建置腳本照常可用。移植自訂的 PGO 巨集可以換成 `PS2X_PGO` 與 `ps2x::pgoFlush()`（[PGO.zh-TW.md](PGO.zh-TW.md) §3.2–§3.3） |

## 6. 重新訓練 PGO，再驗收

任何更新之後，舊 profile 都過期了：程式碼改過的函式拿不到 profile 資料，建置記錄會寫出來。

1. 儀器化建置、訓練、合併、最佳化建置：[PGO.zh-TW.md](PGO.zh-TW.md) §3–§6，用移植現有的工作量檔。
2. 對建置記錄跑 `pgo_train.py check`，對新 EXE 跑指令集掃描。
3. 對最佳化建置做 §4 的功能驗收。這就是要發布的版本。
4. 用 `tools/perf/ab_cpu.py` 做 CPU A/B：
   - 更新後的正式版對上一版正式版；
   - 同一個工作量，成對交換；
   - 結果寫進移植的發布說明。

沒用 PGO 的移植，用一般正式版建置同樣做第 2–4 步。

## 7. 檢查清單

1. 已做快照；已列出基底版本與移植自己的修改。
2. 新基底已合併；生成碼是重新產生的，不是合併的。
3. 乾淨重編；沒有用舊標頭編出的目的檔。
4. 基底閘門、指令集、堆疊框架、子系統檢查通過。
5. 移植的功能驗收，和已部署的版本比較。
6. 已檢查 §5 的行為改變。
7. PGO 已重訓；最佳化建置已驗收並做過 A/B。
8. 和遊戲無關的移植修正已提給基底。
