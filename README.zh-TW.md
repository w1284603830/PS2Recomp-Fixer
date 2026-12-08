# PS2Recomp-Fixer：貼近 PCSX2 行為、可重用的 PS2Recomp 通用基底

[English](README.md)

**PS2Recomp-Fixer** 是 PS2 靜態重編譯器 [ran-j/PS2Recomp](https://github.com/ran-j/PS2Recomp)（commit `eb8688b`）的強化分支。最初在製作商業雙碟 3D PS2 遊戲《新鬼武者 DAWN OF DREAMS》完整 PC 移植時逐步補強了硬體模擬與核心修正，隨後拆出遊戲專屬邏輯完成通用化，並進一步整合與改寫了 PS2 重編譯／模擬器生態中經驗證的硬體、儲存、光碟、音訊、記憶卡、離線工具與 CI 能力。

**本倉庫不含任何遊戲內容。** 這裡僅包含可重複使用的通用基底：靜態重編譯器、EE／IOP 執行期、PCSX2 GS 與 microVU 模組、離線光碟／補丁／探索工具與自動化回歸測試。要移植任何遊戲，請使用你自己合法取得的遊戲副本。

**專案契約：讓任何移植者都能重用的遊戲中立基底。** 共用程式碼只實作客端硬體與主機服務；各遊戲／版本的位址、SDK／函式庫 ABI、overlay 與渲染例外必須由各移植專案明確配置。粒子邊緣等修正對每一款遊戲皆須獨立驗證。開發規範見 [AGENTS.md](AGENTS.md)，通用基底邊界核對見 [docs/REUSABLE_BASE.md](docs/REUSABLE_BASE.md)。

---

## 核心特性與重點

### 硬體模擬與執行精準度
- **PCSX2 硬體 GS**（DX11／DX12）封裝為 `pcsx2gs.dll` 並於獨立執行緒執行，支援倍率提升、FXAA／SSAA、高清材質包非同步載入、獨佔／無邊框全螢幕，以及 DX11 級顯卡／內顯的 CPU 光柵備援。
- **PCSX2 microVU 雙單元（VU1 與 VU0）**：透過 `kzvu`（`dodKzvuInstall`、`PS2_VU0_BACKEND=microvu|interp`）支援 VU1 與 VU0 micro mode，具獨立夾限、執行期 VU 記憶體所有權、可中斷續傳之 VIF0 MPG 上載、CPUID 保護的 AES-NI／AVX 選擇，以及 `VU1Interpreter` 的原始 32 位元符號大小整數 `MAX`／`MINI` 語義。
- **SSE4.1 低階 CPU 基線**：預設建置移除 `/arch:AVX2`；所有 AVX／AVX2／AES-NI 路徑皆受執行期 CPUID 保護，確保無 AVX 的 SSE4.1 舊 CPU 也能穩定執行。
- **SPU2 與主機音訊**：完整 IOP SPU2 聲部、ADPCM、高斯插值、包絡、AutoDMA、貼近 PCSX2 SSE 路徑的混響 FIR、64-tap windowed-sinc 主機重取樣（可用 `PS2_AUDIO_LINEAR=1` 退回線性），以及選用、零外部相依的 WSOLA 音訊時間伸縮器（`PS2_AUDIO_STRETCH=1`），減緩小幅掉幀造成的爆音。
- **SIO2、雙人 DualShock 2 與高耐久記憶卡**：
  - 原版 IOP 手把驅動直接執行，支援獨立雙人 DualShock 2 按鍵／類比搖桿映射與震動（無視窗雙人測試可設 `PS2_PAD2_CONNECTED=1`）。
  - HLE 資料夾記憶卡具備暫存原子替換、作業系統同目錄鎖檔、UTF-8／Unicode 路徑與輪替備份（`ps2_host_os`）。
  - 選用 SIO2 `0x81` 原始 8 MiB `.ps2` 記憶卡（`PS2_SIO2_MC0`／`PS2_SIO2_MC1`），使用查表法 ECC（無須 `POPCNT`）、原子落盤、損毀復原與輪替備份，並附獨立唯讀 `mcfs` 記憶卡檔案系統讀取器。
- **IPU 與影片節奏**：硬體 IPU（`IDEC`／`BDEC`／`VDEC`／`CSC`）支援 `libmpeg`／Sofdec 播放，HLE MPEG 走 FFmpeg，並提供選用的畫面節奏控制（`PS2_PACE`）。
- **EE 核心、多 ELF 與 Overlay**：
  - 完整 EE 排程器：執行緒優先度、`Suspend`/`Wakeup` 回傳值、`DI`/`EI` 臨界區、被遮罩中斷保留、真實時間 NTSC 59.94 Hz VBlank、獨立中斷堆疊，以及多 ELF 系統呼叫 `LoadExecPS2`（`0x06`）與 `ExecPS2`（`0x07`）（先完整驗證 ELF、拒絕 `rom0:`，並確認目標有預先重編譯的程式碼：開機 ELF 本身、以 `trustExecElfCrc32`／`PS2_EXEC_TRUSTED_CRC32` 宣告的 CRC32，或與載入內容相符的已註冊 overlay 映像；不符合就在動到 EE RAM 之前拒絕，之後才清除使用者 RAM、載入區段與封送 `argc`/`argv`）。
  - 執行期動態程式碼覆蓋層（`ps2_overlays`、`ps2_recomp` `[overlay]` 模式），依 RAM 現場簽章動態派發。
  - `native = ["名稱@0x位址"]` 選取器，保護與 SDK 同名的遊戲自訂函式不被替換。
- **IOP、SIF 與光碟系統**：
  - 獨立執行緒 IOP、核心臨界區、`thmsgbx` 信箱、統一 `sysmem`/`loadcore` 記憶體池、Scratchpad 邊界安全 SIF 傳輸、IOP 反向呼叫 EE `sceSifCallRpc`（`sifcmd` #16）、每客戶端 NOWAIT 重疊追蹤，以及 `IOPRP` ROMDIR 診斷解析。
  - EE／IOP 共用執行期光碟讀取器（`Ps2DiscImage`），原生支援 **ISO、BIN+CUE、CSO v1/v2 與 CHD v5**（deflate／LZMA／Huffman／FLAC／Zstd）、雙層 **DVD9**、換碟、UTC+9 日本時間完整進位、選用 HLE `CDVDFSV`（讀取失敗經 `sceCdGetError` 回報），以及依光碟開機前綴／`SYSTEM.CNF` 自動推導 `rom0:ROMVER` 區碼。

### 移植流程、探索與診斷工具
- **零外部相依光碟與補丁工具組**：`tools/new_port.py`（支援 ISO／BIN+CUE／CSO／CHD 與 `--pnach`）、`tools/iso_extract.py`、`tools/chdunpack/`（C++20 多執行緒 CHD v5 解包器）、`tools/ps2_disc_toolkit/`（支援 `PS2PACK1`/`PS2PACK2` 封裝與檢驗）、`tools/pnach.py`（PCSX2 ELF CRC、離線 `.pnach` 套用與執行期開關匯出）。
- **遺漏 PC 收集與無頭探索**：`PS2_MISSES_FILE`／`--misses` 去重紀錄遺漏重編譯目標 PC 並標註所屬 overlay、中立 `PS2_RAM_DUMP*` 別名，以及離線輔助工具 `tools/explore_capture.py`（`run`、`merge-misses`、可選擇執行重建指令並寫入 `recomp.toml` `entry_points` 的 `apply-misses`、`inspect-ram` 含 MIPS 函式序言掃描）。
- **離線優先 `ps2autotests` 測試框架**：`tools/run_ps2autotests.py`（預設零網路、僅顯式 `--fetch` 下載鎖定版本的 `unknownbrackets/ps2autotests`），每個測試可用 `--prepare-cmd` 先重編譯與建置，自動過濾執行期日誌、產生 unified diff、`--known-diff`、`--reclassify` 與 Markdown 摘要。靜態重編譯器只能執行建置時納入的程式碼，因此每個測試 ELF 都要各自重編譯與建置。
- **選用金手指與修改器（預設屏蔽編出）**：F2 `cheats.ini` 面板（`-DPS2X_ENABLE_CHEAT_MENU=ON`）與 F3 移植自訂修改器（`-DPS2X_ENABLE_TRAINER=ON`），倉庫本身不附任何遊戲金手指。
- **遊戲內選單（預設關閉）**：`ps2_host_menu.h`，在遊戲中長按 Escape 或 1P 的 START 開啟，由 PCSX2 GS 繪製：顯示模式、視窗大小、內部解析度、音量、震動、手把、效能列與診斷包。由移植開啟並為每一列提供 hook；通用 runner 在 `game.ini` 設 `host_menu = 1`（見 [docs/GAME_PORTING.md](docs/GAME_PORTING.md) 第 9 節）。
- **主機端最佳化**：UTF-8 程序代碼頁、日誌家目錄路徑隱碼（`ps2_hide_home.h`）、單一 deadline 限幀器，以及 `tools/perf/` 效能與 ISA 掃描腳本。
- **clang-cl 正式版路線（PGO 與 ThinLTO）**：PS2Recomp 預設用 clang-cl 建置，LLVM 23.1.5 由 `tools/fetch_llvm.py` 取得；`build_all.ps1 -Pgo generate|use -Lto runtime|all`、讓訓練自行結束的 `ps2x::pgoFlush()` 與 `PS2_EXIT_AFTER_SECONDS`／`PS2_EXIT_AFTER_FIELDS`、`tools/pgo/pgo_train.py`（run／merge／report／check）與 `tools/perf/ab_cpu.py`（不重疊核心同時 A/B）。每個移植各自訓練自己的 profile：[docs/PGO.zh-TW.md](docs/PGO.zh-TW.md)。

完整歷程清單：[IMPROVEMENTS.zh-TW.md](IMPROVEMENTS.zh-TW.md)（英文 [IMPROVEMENTS.md](IMPROVEMENTS.md)）。
相對於上游 `eb8688b` 的逐行差異維持在 [patches/README.md](patches/README.md) 的 25 份有序補丁中（已全數套用於庫內源碼，並由自動化測試逐位元組驗證一致）。

---

## 借用與參考來源標註

本倉庫整合、改寫或參考了多個開源 PS2 專案與公開規格。所有借用元件皆保留原始授權與出處；完整檔案級清冊與授權全文見 [THIRD_PARTY.md](THIRD_PARTY.md) 與 `docs/licenses/`。

| 上游專案／公開規格 | 版本／參考來源 | 本專案借用／改寫範圍 | 授權 |
|---|---|---|---|
| **[ran-j/PS2Recomp](https://github.com/ran-j/PS2Recomp)** | `eb8688b`（另納入 PR #384 GIF FLG=3） | 靜態重編譯器（`ps2xRecomp`）、分析器（`ps2xAnalyzer`）、EE 執行期（`ps2xRuntime`）、IOP 模擬器（`ps2xIOP`）與 `ps2xTest`；以 `patches/` 下 23 份有序補丁維護所有擴充 | GPL-3.0 |
| **[PCSX2/pcsx2](https://github.com/PCSX2/pcsx2)** | `2954ebe`、`646df006a4` | 硬體 GS（DX11／DX12）與 `common/`（`third_party/src/pcsx2gs/`）、microVU0／microVU1 核心（由 `kzvu` 編譯）、IPU MPEG-2 VLC 表（`ps2_ipu_vlc.h`）、SPU2 混響 FIR SSE 參考實作與硬體行為基準 | GPL-3.0-or-later |
| **[drakolordx7/KillzoneRecomp](https://github.com/drakolordx7/KillzoneRecomp)** | `ext/kzvu` | 封裝 PCSX2 microVU 的靜態函式庫 `kzvu`（`third_party/src/kzvu/`，本倉庫進一步接通 microVU0 `kzvu0*` 並補上執行期 CPUID 保護）及註解引用之執行期修正 | GPL-3.0 |
| **[thiagordsfx/urban-reign-recomp](https://github.com/thiagordsfx/urban-reign-recomp)** | `thirdparty/pcsx2`、`gs_pcsx2_backend.cpp` | `pcsx2gs.dll` C 介面與編譯架構（`third_party/src/pcsx2gs/pcsx2-gs/`）、執行期橋接層（`dod_pcsx2_gs.cpp`）及 IPU 整合譜系 | GPL-3.0 |
| **AC5-Recomp**（經由 `urban-reign-recomp`） | `runtime/src/ps2_ipu.c`、`ps2_ipu_dct.inc` | IPU MPEG 解碼核心（`third_party/src/PS2Recomp/ps2xRuntime/src/lib/ipu/`） | Apache-2.0（與 GPL-3.0 相容） |
| **[exoteric33/ps2-native-recomp](https://github.com/exoteric33/ps2-native-recomp)**（建基於 Samir Nuri 的 `ps2-web-recomp`） | `f6d3068`（2026-12-06） | 針對本專案 SSE4.1／C++20 基線改寫並整合：原子落盤／檔案鎖與記憶卡輪替備份（`ps2_host_os.{h,cpp}`、`MemoryCard.cpp`）；零相依 WSOLA 音訊伸縮器（`ps2_audio_stretch.{h,cpp}`）；`ps2_stick_map.h`、`ps2_hide_home.h`、`ps2_picture_pace.h`；離線 `tools/chdunpack/`、`tools/ps2_disc_toolkit/` 與 `tools/pnach.py`；執行期共用 `Ps2DiscImage` 編解碼與 ISO9660／DVD9 讀取器（`ps2xIOP/src/disc/`）；SIO2 原始 `.ps2` 記憶卡與 `mcfs`（`ps2xIOP/src/sio2/`）；`ps2_romdir.{h,cpp}` 與 HLE `cdvdfsv.cpp`；另參考其設計流程獨立實作 `PS2_MISSES_FILE`、`LoadExecPS2`/`ExecPS2` 與離線優先的 `tools/run_ps2autotests.py` | [MIT](docs/licenses/ps2-native-recomp-MIT.txt) |
| **[MAME](https://github.com/mamedev/mame) 與 [libchdr](https://github.com/rtissera/libchdr)** | `chd.cpp` 格式規範 | `chdunpack`、`ps2_disc_toolkit` 與 `ps2xIOP/src/disc/` 採用之 CHD v5 結構、CD 分幀與 LZMA 字典格式規範 | [BSD-3-Clause](docs/licenses/MAME-libchdr-BSD-3-Clause.txt) |
| **[unknownbrackets/maxcso](https://github.com/unknownbrackets/maxcso)** | `README_CSO.md` | CISO v1／v2 區塊索引與壓縮格式規範 | ISC |
| **[unknownbrackets/ps2autotests](https://github.com/unknownbrackets/ps2autotests)** | `97469ffbed8631277b94e28d01dabd702aa97ef3` | 選用外部 PS2 硬體測試集，僅在顯式執行 `tools/run_ps2autotests.py --fetch` 時下載（不納入 git 倉庫） | ISC |
| **[ps2dev/ps2sdk](https://github.com/ps2dev/ps2sdk)**、**[ps2dev/mymc](https://github.com/ps2dev/mymc)**、**[ps2tek](https://psi-rockin.github.io/ps2tek/)**、**ECMA-119／130** | 公開硬體與 SDK 規範 | `mcman`／ECC、`romimg`／ROMDIR、`libcdvd`、`thmsgbx`、SIF／SIO2 暫存器與 ISO9660／CD-ROM XA 規格參考 | AFL-2.0／公有領域／公開標準 |
| **其他 PS2Recomp 社群移植專案** | 逐項標註於原始碼註解 | 交叉核對 `god-of-war-recomp`、`sotc-vibe-pc`、`godhand-recomp` 等專案之硬體行為發現 | 詳見原始碼註解 |

> **刻意未從 `ps2-native-recomp` 借用的項目**：WebGPU compute GS（`hwdraw.cpp`）、執行期 EE DLL 編譯器（`ee_live.cpp`）、內聯軟浮點產生標頭、遞迴 `[[clang::musttail]]` 直譯器與寫死之遊戲序號清冊——以維持本專案的 PCSX2 DX11／DX12 GS、SSE4.1 低階硬體基線、精簡產生碼與遊戲中立契約。

---

## 目錄結構

| 路徑 | 內容 |
|---|---|
| `third_party/src/PS2Recomp/` | 強化後的 PS2Recomp（`ps2xRecomp`、`ps2xAnalyzer`、`ps2xRuntime`、可獨立建置的 `ps2xIOP`、`ps2xTest`） |
| `third_party/src/pcsx2gs/` | PCSX2 硬體 GS 動態庫 `pcsx2gs.dll`（C 介面位於 `pcsx2-gs/include/pcsx2gs_api.h`） |
| `third_party/src/kzvu/` | PCSX2 microVU0／microVU1 靜態庫 `kzvu.lib`（源自 KillzoneRecomp） |
| `fetch_deps.ps1`、`third_party/sources.lock.json` | 下載未修改且鎖定 SHA256 的外部相依（`raylib`、`SDL2`、`ELFIO`、`fmt`、`rabbitizer`、`toml11`、`libdwarf`、`nlohmann/json`、PCSX2 `646df006a4`、FFmpeg） |
| `build_all.ps1` | 依序建置 `kzvu`、`pcsx2gs`、`PS2Recomp` 並執行具名例外測試閘門 |
| `tools/` | `new_port.py`、`iso_extract.py`、`chdunpack/`、`ps2_disc_toolkit/`、`pnach.py`、`explore_capture.py`、`run_ps2autotests.py`、`merge_stubs.py`、`sync_generated*.py`、`check_test_results.py`、`diag/`、`perf/`（[tools/README.md](tools/README.md)） |
| `examples/generic_runner/main.cpp` | 由 `game.ini` 與 CLI 參數（含 `--misses`、`--iso`、`--elf`）驅動的遊戲中立通用入口 |
| `examples/dod_runner/` | 原雙碟移植專案之參考入口與已隔離之歷史固定範圍腳本（預設不編譯） |
| `patches/` | 從上游 `eb8688b` 重現 `third_party/src/PS2Recomp/` 的 23 份有序補丁（[patches/README.md](patches/README.md)） |
| `tests/` | 離線 Python 單元測試、C++ 邊界測試套件（`build/boundaries`）與上游補丁逐位元組檢查（[tests/README.md](tests/README.md)） |
| `docs/` | 移植指南（[GAME_PORTING.md](docs/GAME_PORTING.md)）、通用基底界線（[REUSABLE_BASE.md](docs/REUSABLE_BASE.md)）、回歸指南（[REGRESSION_TESTING.zh-TW.md](docs/REGRESSION_TESTING.zh-TW.md)）、跨裝置最佳化（[CROSS_DEVICE_OPTIMIZATION.zh-TW.md](docs/CROSS_DEVICE_OPTIMIZATION.zh-TW.md)）、PGO 正式版建置（[PGO.zh-TW.md](docs/PGO.zh-TW.md)）、把移植更新到新版基底（[SYNC_TO_PORT.zh-TW.md](docs/SYNC_TO_PORT.zh-TW.md)）、生態調查（[ECOSYSTEM_SURVEY.zh-TW.md](docs/ECOSYSTEM_SURVEY.zh-TW.md)）、金手指／修改器說明、第三方授權與歷史開發筆記 |

原始碼之間以相對路徑互參，請保持 `third_party/src/<模組>` 的目錄結構。

---

## 環境需求

- Windows 10／11 x64，CPU 支援 **SSE4.1**（不強制要求 AVX／AVX2）
- Visual Studio 2022，安裝「使用 C++ 的桌面開發」與「C++ CMake 工具」（實測 MSVC 19.44、CMake 3.31）
- `git` 與 Windows PowerShell 5.1
- Python 3.9 以上（建置測試閘門 `tools/check_test_results.py` 與各離線工具／測試需要）
- 約 2 GB 可用磁碟空間（供相依下載與完整建置）
- LLVM 23.1.5，PS2Recomp 預設以 clang-cl 建置（`python tools/fetch_llvm.py` 下載一次官方套件，約 900 MB，核對 SHA-256 後解壓約 260 MB 到 `third_party\_llvm\`）；用 `-Toolchain msvc` 時不需要

---

## 建置

請於 **PowerShell** 執行（不要用 Git Bash，它會把 `/DWIN32` 類旗標轉成路徑）：

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File fetch_deps.ps1
python tools/fetch_llvm.py
powershell -NoProfile -ExecutionPolicy Bypass -File build_all.ps1
```

`build_all.ps1` 依序建置 `kzvu.lib`、`pcsx2gs.dll` 與 PS2Recomp（`ps2_recomp.exe`、`ps2_analyzer.exe`、`ps2_runtime.lib`、`ps2EntryRunner.exe` 及測試程式），並依 suite／名稱／狀態驗證 `ps2x_tests` 具名歷史例外，以及全部 9 套 IOP 測試與 45 項 GS 快取測試。常用參數：`-BuildDir <資料夾>`、`-Part kzvu|gs|ps2recomp`、`-NoTests`、`-CheatMenu`、`-Trainer`、`-Toolchain clang|msvc`、`-LlvmDir <LLVM>`；正式版建置另有 `-Pgo off|generate|use`、`-PgoProfile <merged.profdata>`、`-Lto off|runtime|all`。

PS2Recomp 預設用 clang-cl 與 lld-link 23.1.5 建置，也就是各移植發布時用的編譯器；找不到 LLVM 時建置會停下並說明，不會自動改用別的編譯器。`-Toolchain msvc` 照舊用 Visual Studio 建置（資料夾 `build\ps2recomp`），兩者通過同一個測試閘門。

```powershell
powershell -NoProfile -ExecutionPolicy Bypass -File build_all.ps1 -Part ps2recomp                      # build\clang\ps2recomp
powershell -NoProfile -ExecutionPolicy Bypass -File build_all.ps1 -Part ps2recomp -Pgo generate        # 儀器化
powershell -NoProfile -ExecutionPolicy Bypass -File build_all.ps1 -Part ps2recomp -Pgo use -PgoProfile pgo-train\merged.profdata
powershell -NoProfile -ExecutionPolicy Bypass -File build_all.ps1 -Part ps2recomp -Toolchain msvc      # build\ps2recomp
```

kzvu 與 GS DLL 仍用 MSVC 建置。profile 來自你的遊戲，所以訓練是每個移植發布前的工作：[docs/PGO.zh-TW.md](docs/PGO.zh-TW.md)（[English](docs/PGO.md)）。

以下獨立測試無須先執行 `fetch_deps.ps1` 即可直接建置驗證：

```powershell
# 90 項儲存、編碼、光碟、WSOLA 音訊、主機工具、overlay 與 SIO2 記憶卡邊界測試
cmake -S tests -B build/boundaries -G "Visual Studio 17 2022" -A x64
cmake --build build/boundaries --config Release --parallel
ctest --test-dir build/boundaries -C Release --output-on-failure

# 全部 9 套獨立 ps2xIOP 模擬器／SIO2／CDVD／SIF／ROMDIR 測試
cmake -S third_party/src/PS2Recomp/ps2xIOP -B build/iop -G "Visual Studio 17 2022" -A x64 -DPS2X_IOP_BUILD_TESTS=ON
cmake --build build/iop --config Release --parallel
ctest --test-dir build/iop -C Release --output-on-failure
```

`ps2EntryRunner.exe` 僅內含空函式表，用於確認執行期連結無誤；實際移植遊戲需要產生碼與專屬入口（見下節）。

---

## 新移植快速開始

```powershell
python -I tools/new_port.py --iso D:\games\MyGame.chd --out D:\ports\mygame --title "My Game"
```

`tools/new_port.py` 支援 **ISO、BIN+CUE、CSO、CHD 或單獨 ELF**（可搭配 `--pnach <file.pnach>`），會自動讀取 `SYSTEM.CNF`、複製並檢驗開機 ELF，產生 `recomp.toml`、`game.ini` 與 `PORT_STEPS.md`。輸出資料夾必須位於本倉庫之外，遊戲檔案一律不提交。

---

## 選用金手指工具（預設屏蔽）

兩者預設皆**不編入**：不攔截 F2／F3、不讀取金手指檔、不寫入客端記憶體。

| 工具 | 開啟方式 | 文件 |
|---|---|---|
| F2 金手指面板：由各遊戲自己的 `cheats.ini` 提供 RAM 金手指 | `-DPS2X_ENABLE_CHEAT_MENU=ON` 或 `build_all.ps1 -CheatMenu` | [docs/CHEATS.md](docs/CHEATS.md) |
| F3 修改器面板：由各移植專案自訂登錄開關／選項（`ps2_trainer.h`） | `-DPS2X_ENABLE_TRAINER=ON` 或 `build_all.ps1 -Trainer` | [docs/TRAINER.md](docs/TRAINER.md) |

---

## 移植一款遊戲

1. **抽取光碟檔案**（支援 ISO／BIN+CUE／CSO／CHD）：`python tools/iso_extract.py <光碟> <輸出資料夾> [最大位元組]`，或以 `tools/` 下之 `ps2_disc_toolkit` 檢驗與封裝。
2. **選用靜態 `.pnach` 補丁**：使用 `python tools/pnach.py ...`（或透過 `tools/new_port.py --pnach`）。
3. **建立函式表與辨識 SDK**：以 Ghidra（`ps2xRecomp/tools/ghidra/ExportPS2Functions.java`）匯出函式，依該遊戲 ELF 區段核對並用 `ps2_analyzer` + `tools/merge_stubs.py` 合併。原參考遊戲的固定範圍腳本已移至 `examples/dod_runner/tools/`，需改為目標遊戲自身範圍後使用（[tools/README.md](tools/README.md)）。
4. **重編譯與同步**：執行 `ps2_recomp <設定.toml>`（動態覆蓋層或 `LoadExecPS2` 鏈結之次要 ELF 可用 `[overlay]` 模式），再以 `tools/sync_generated*.py` 同步進 `ps2xRuntime/src/runner/`。
5. **探索與補齊遺漏目標 PC**：執行時加上 `--misses misses.txt`（或 `PS2_MISSES_FILE`），或用 `python tools/explore_capture.py run ...` 進行限時探索，以 `apply-misses <recomp.toml> <misses...> [--rebuild-cmd "..."]` 把主 ELF 的遺漏位址寫入 `recomp.toml`（或用 `merge-misses --format toml` 只列出），重複到不再出現新的遺漏，並用 `inspect-ram --scan-mips` 檢視 RAM 傾印與產生 `[overlay]` 範本。
6. **設定 `main.cpp` 與 `game.ini`**：複製 `examples/generic_runner/main.cpp`，依 [docs/GAME_PORTING.md](docs/GAME_PORTING.md) 傳入該遊戲專屬的 `gs_options`、`gparam`、成功 `loadELF` 後套用的 IPU／MPEG／字型設定、`dodKzvuInstall(runtime, "microvu")`，以及選用的 `PS2_VU0_BACKEND`、`PS2_AUDIO_STRETCH`、`PS2_PACE`、`PS2_SIO2_MC0`/`PS2_SIO2_MC1`。
7. **部署必要檔案於執行檔旁**：`pcsx2gs.dll`、`resources\`（取自 `third_party/src/pcsx2gs/pcsx2-gs/resources`）、`SDL2.dll`（`third_party/src/SDL2-2.30.9/lib/x64`）、建置複製的 FFmpeg DLL，以及你合法取得的遊戲媒體。
8. **正式版建置**：移植功能完成後，用 clang-cl 與以你的遊戲訓練的 profile 建置（儀器化建置、腳本化且自行結束的工作量、合併、最佳化建置、A/B 量測），然後重做完整功能驗收：[docs/PGO.zh-TW.md](docs/PGO.zh-TW.md)。

---

## 測試與驗證

2026-12-08 於本地 Windows（clang-cl 與 MSVC）分支 `feat/20261208-host-menu` 之完整回歸結果（完整歷史見 [BUILD_VERIFICATION.md](BUILD_VERIFICATION.md)）：

| 測試套件 | 結果（2026-12-08） |
|---|---|
| `ps2x_tests`（`build_all.ps1`） | **500 項／476 通過／24 項既有具名例外／0 新增失敗**，clang-cl 23.1.5（預設）與 `-Toolchain msvc` 皆同；`-Pgo generate`、`-Pgo use`、`-Lto runtime`、`-Lto all` 建置在上游補丁 #26 新增一項測試之前通過同一道閘門 |
| `ps2xIOP` 套件（整合與獨立 `build/iop`） | **9／9 全數通過**（emulator、imports、compat 18/18、import version 6/6、SPU2、mailbox 6/6、SIF DMA/intr 10/10、SIO2 MC/2P 2/2、SIF/CDVD/ROMDIR 6/6） |
| GS 快取測試 | **45／45 通過** |
| 邊界測試 CTest（`build/boundaries`） | **106／106 通過**（CHD／zstd、ISO／BIN+CUE／CSO／CHD／DVD9 光碟、WSOLA 音訊、VFS／UTF-8／CP932／GBK／Big5 編碼、記憶體／VAG、overlay、主機工具、記憶卡耐久度、SIO2 ECC／mcfs／2P，以及 16 個以 clang-cl ASan／UBSan 編譯的 C++ 測試 `sanitizers-*`） |
| 離線 Python 測試（`unittest discover -s tests`） | **Windows 上 332 項：331 通過、0 失敗、1 項跳過**（POSIX 堆疊上限測試）；C++ 測試在 Windows 用 clang-cl 加 ASan／UBSan 編譯，Linux 用 `g++`（見 [tests/README.md](tests/README.md)）；含 **28／28** 上游補丁逐位元組往返一致驗證（`test_upstream_patch.py`）與 PGO／A/B 工具測試（`test_pgo_train.py`） |
| 以 `ps2x_tests` 為工作量的 PGO 流程 | 儀器化建置 → `pgo_train.py run`／`merge`／`report` → `-Pgo use` 建置：測試通過，`pgo_train.py check` 能抓到刻意加入的控制流程改動 |
| GitHub Actions CI（[neutral-base.yml](.github/workflows/neutral-base.yml)） | 每次 push／PR 執行 4 個工作：`headless`（Ubuntu）、`windows-gs`、`windows-boundaries`（含 Windows 離線 Python 與補丁驗證）、`windows-iop`（9 套獨立 IOP 測試）；`headless` 只回報結果、不讓整體失敗（同一批 C++ 測試也在 `windows-boundaries` 以 clang-cl 執行）。完整 `ps2x_tests` 建置放在手動觸發的 [ps2x-tests.yml](.github/workflows/ps2x-tests.yml)，分 `msvc`、`clang`、`clang-pgo`（完整 PGO 流程）三個工作。PR #20 的最後一次執行與 `main` 在 `759c4ba` 的 push 皆 4 個工作全數通過，含 `headless`（Linux 上的 `g++`）（見 [BUILD_VERIFICATION.md](BUILD_VERIFICATION.md)） |

> **證據邊界聲明**：基底建置、合成單元測試與空 runner 通過僅代表共用機制正確，不能代替實際遊戲流程、畫面與聽感驗收，亦不保證其他顯卡或遊戲相容。各遊戲驗收請遵循 [docs/REGRESSION_TESTING.zh-TW.md](docs/REGRESSION_TESTING.zh-TW.md)（[English](docs/REGRESSION_TESTING.md)）、[docs/NEUTRAL_BASE_MIGRATION.md](docs/NEUTRAL_BASE_MIGRATION.md)、[docs/PARTICLE_EDGE_PROFILES.md](docs/PARTICLE_EDGE_PROFILES.md) 與 [docs/HOST_TIMING.md](docs/HOST_TIMING.md)。

---

## 作者與授權

- **作者**：She39（原 PC 移植與 `PS2Recomp-Fixer` 基底）。
- **授權**：**GNU General Public License v3.0**（`LICENSE`）。所有第三方元件、精確來源 commit 與授權條款詳見 [THIRD_PARTY.md](THIRD_PARTY.md) 與 `docs/licenses/`。

本專案與 Sony Interactive Entertainment、Capcom、PCSX2 團隊無關。PlayStation 2 是 Sony Interactive Entertainment 的商標。
