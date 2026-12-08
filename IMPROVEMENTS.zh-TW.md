# 我們對 PS2Recomp 的改進（相對上游 ran-j/PS2Recomp eb8688b）

完整差異：`patches/PS2Recomp_vs_upstream_eb8688b.diff`（97 個檔，+17,351／−494 行；在上游 eb8688b 原始碼裡 `git apply -p1` 可重現本資料夾的內容，只差換行符）。
每一項的來龍去脈、驗證方式都在 `docs/DoD_RUNTIME_PATCHES.md`（下表括號裡的數字是那份記錄的列號）。程式碼裡的修改多半標有 `[DoD]` 註解，**這只是歷史標記，不代表只適用新鬼**；真正只屬於新鬼的部分在最後一節。

## 一、重編譯器 ps2xRecomp（產生的 C++ 正確性）

- MMI／FPU／VU0 巨集指令語義全面對照 PCSX2 修正：PMFHL.LW、PEXT/PPAC 類、FPU 比較／MIN／MAX、VU0 FMAC 更新 MAC 旗標、VCLIP 正負位元、CFC2/CTC2 讀寫 R 暫存器遮罩、VRNEXT LFSR（39、41、70、143 前置）
- 分支 BLEZ/BGTZ/BLTZ/BGEZ（含 likely／AL）改比 64 位元（56）
- 只經函式指標呼叫的函式補起點：`tools/find_missing_function_starts.py`、`scan_code_pointers.py`；switch 跳轉表目標：`scan_jump_tables.py`（42、83）
- 片段函式改走母函式入口：`prefer_parent_entries.py`（123）

## 二、EE 核心、執行緒、中斷

- 執行緒優先度允許 0、ChangeThreadPriority 回傳舊值、Suspend/WakeupThread 回傳執行緒 ID（13、15、64）
- VSync／alarm 以真實時間推進，不再因核心呼叫不計週期而只剩 2 Hz（17）；VBlank 用 NTSC 59.94 Hz（76），主機時間不再超實時償還（88、99）
- DI/EI 臨界區不被中斷或時間片搶占（66）；被遮罩的中斷保留狀態、重新允許時才進（52）；INTC_STAT 寫 1 清除語義（45）
- checkpoint 讓出時遞迴入口誤判為已返回（44）
- 中斷／alarm 處理堆疊不再從 RAM 頂端切（蓋掉遊戲堆疊）、用完回收（14、137）
- 每條客體執行緒的 VU0 暫存器分開，但 R（亂數）全執行緒共用、vf0 初始化為 (0,0,0,1)（58、143）
- SetupHeap 上限、SIF 命令封包不用遊戲 heap（72、74）
- 卡住傾印含客體執行緒表（139）

## 三、DMA、記憶體、計時器

- IPU DMA ch3/ch4、SPR DMA chain 模式、DMA 位址 bit31（25、26、51）
- D_ENABLEW→D_ENABLER、CHCR 讀取不清 STR、D_STAT 清除語義（53、65、52）
- DMA chain 第三層巢狀 CALL（114）、超過 4096 tag 不截斷（43）
- 任何寬度的寫入都會派送 DMAC 完成中斷（71）
- EE 計時器 T3 以 H-BLANK 計數、延遲計算的計時器（46、118）
- GS CSR.FIFO 讀值（69）

## 四、VIF／GIF／GS

- VIF1 UNPACK 語義對照 PCSX2（WL=0、fill、V2/V3/V4-5、STMOD、mask），並改成預先選好的快速路徑（43、121）
- VIF1 chain 改為邊執行邊讀（SIGNAL 處理器之後寫入的資料才讀得到）（28）
- GIF FLG=3、IMAGE 跨傳輸續傳、PATH3 續傳狀態在重設時清除（34、108）
- GS 暫存器 0x59–0x5F 不再當特權暫存器（33）；GS SIGNAL/FINISH 產生 EE 中斷（27）
- libvifpk 替換函式改寫 DMA 標籤 QWC 的根因（113）
- sceGsResetPath／sceVpu0Reset 真的重設（102）；GsSetCrt 寫 SMODE1（38）

## 五、PCSX2 硬體 GS（pcsx2gs.dll）與 VU1（kzvu）

- `third_party/src/pcsx2gs`：PCSX2 2954ebe 的 GS（DX11/DX12）包成 DLL，C 介面 `pcsx2gs_api.h`；runtime 端 `gs/dod_pcsx2_gs.cpp` 在獨立 GS 執行緒餵資料、子視窗呈現（36、37、67）
- GS 修正：PACKED 續傳越界、Target::Update 崩潰、場偏移（60、90、100）；高清紋理替換的上傳預算、保留、多執行緒載入、場景預讀（129、140）；FXAA/SSAA（130）；關窗崩潰（131）
- 全螢幕／無邊框：只由 D3D 子視窗呈現、父視窗不再交換黑色 OpenGL 畫面；獨佔全螢幕焦點判斷用主視窗（145）
- 放大解析度：特效 sprite 周圍不再出現 1 像素細線（小數座標、雙線性、圖集取樣；與 PCSX2 #5851／#6396 同類）。場景粒子的貼圖範圍向內縮「實際讀到的最粗 mip 層」的半個 texel，有無 mipmap 都處理（`DoDNativeParticleEdges`；`DOD_PARTICLE_EDGES=0` 關閉）（146）
- 顯卡選擇：`gs_options` 的 `adapter=<名稱>`；未指定時照 Windows「圖形設定」對該執行檔的選擇，否則用高效能硬體顯卡（以前 D3D11 固定用 adapter 0，很多筆電因此跑在內顯）；實際使用的顯卡寫到 `logs\gpu.txt`（147）
- 主機端選單 API v3（`pcsx2gs_api.h`）：靠左面板（`begin_panel`）、提示文字（tooltip）、ImGui 字型合併系統中文字型（150）
- `third_party/src/kzvu`：PCSX2 microVU（646df006a4）做成靜態庫取代上游 VU1Interpreter（50）；後備直譯器 65536 週期截斷修正（138）

## 六、IPU／MPEG 影片

- 完整 IPU（AC5 的 `ps2_ipu.c`，Apache-2.0，經 Urban Reign）：IDEC/BDEC/VDEC/CSC，快照重跑不丟資料（24、40、54、55）
- sceIpuInit HLE 不再寫死別款遊戲位址（29）；libdma Recv 系列（31）
- FFmpeg 解 MPEG 的 HLE 路徑（`PS2X_ENABLE_FFMPEG`）
- 高清影片替換（`dod_hd_cg.h`）改由背景執行緒預先解碼最多 8 張：遊戲執行緒不再拿著 MPEG 鎖解 1080p HEVC，播放與聲音不再卡頓（149）
- 高清影片路線不再讓影片卡死：它的 CH4 佇列遠比 IPU 超前，每段影片約第 26 張時會讀到 CD 還沒補上的環形緩衝區（上一段影片的殘留、再重送影片開頭）；殘留裡的序列結束碼以前會讓影片提前結束，遊戲就永遠等不到畫面。現在這條路線的序列結束碼不再結束影片（由遊戲自己的 sceMpegReset 結束），高清畫面用完就沿用最後一張。超前讀取本身（讓 CH4 依 IPU 速度送資料）尚未處理（151）

## 七、IOP（ps2xIOP，直接跑原版 IRX）

- loadcore `start(argc, argv)`、SIFMAN 開機即初始化、sceSifBindRpc／GetOtherData、EE→IOP RPC 走真的伺服器執行緒（3、4、5、20、47）
- sysclib look_ctype_table、wmemcopy/wmemset（19、61）；stdio printf 格式化（7）
- 臨界區（CpuSuspendIntr）內不處理 DMA 完成、不切換執行緒（68）；LWL/LWR 延遲槽、heap 重用、執行緒外 WaitSema/DelayThread（75）
- IOP 跑在獨立主機執行緒（78、84）
- **SIO2＋DualShock2**（手把、震動）（32、127）
- **SPU2 完整模擬**：聲部、ADPCM、高斯插值、包絡／音量滑動對照 PCSX2、AutoDMA 速率、殘響（85、89、106、111、112、115）

## 八、光碟（CD／DVD）

- EE 端 `sceCdSearchFile` 直接索引 ISO9660 真實 LBN，sceCdCallback／sceCdRead 通知（8、9）
- 雙層 DVD9 第 1 層（95）；換盤（sceCdTrayReq）（80、81）

## 九、主機端

- 手把：SDL2 動態載入、Sony 手把、震動（`dod_gamepad.cpp`）（127）
- 限幀：單一 deadline pacer，VSync 關閉，遊戲時鐘不受影響（128、`dod_host_pacer`）
- UTF-8 程序代碼頁 manifest：任何字元的資料夾都能執行（144）
- 主機音量（`dod_audio_settings.h`）、按鍵設定解析（`dod_input_settings.h`）
- 雙顯卡筆電：範例 runner 匯出 `NvOptimusEnablement`／`AmdPowerXpressRequestHighPerformance`（自己的 runner `main.cpp` 照抄即可）（147）

## 十、效能

IOP 推進、chain 緩衝池、getenv 快取（77）；計時器（118）；GS 命令區塊不先清零（120）；VIF1 UNPACK 快速路徑（121）；排程器快速跳轉（122）。

## 十一、診斷工具（環境變數，平常不設就不作用）

`DOD_PERF`、`DOD_FPS`、`DOD_FRAME_CAPTURE_DIR`、`DOD_GS_CAPTURE`、`DOD_LAYER_LOG`、`DOD_VIF_EVENTS`、`DOD_ADMA_WATCH`、`DOD_SPU2_WAV`／`DOD_SPU2_STATS`、`DOD_RAM_DUMP`、`DOD_HANG_DUMP_AT`、`DOD_RNG_TRACE`、`DOD_PAD_SCRIPT`、`DOD_TEST_AUTOSTART`、`DOD_TEST_EXIT_AFTER`、`PS2X_PRESENT_STATS` 等。`DOD_LINE_CAPTURE_DIR`（按 F8 或 `DOD_LINE_CAPTURE_AT=<秒數,…>`）：存 GS 輸出、之後幾幀每次繪製的 PCSX2 傾印與逐筆記錄（`dod_draws.tsv`、`dod_sprites.tsv`，以及把繪製分成 3d／particle／world-sprite／hud／post／fill／cg 的摘要；`DOD_LINE_CAPTURE_MODE=light|ab`）（148）。`DOD_PRESENT_SHOT=<資料夾>:<第幾次呈現>:<每幾次>:<張數>`：含選單的最終畫面（150）。`DOD_MPEG_ES_DUMP=<資料夾>`：存下高清路線每段影片收到的視訊資料，用來和影片原檔比對；`DOD_CG_TEST_SEQEND_AT=<張數>`：在那一張插入序列結束碼（151）。外部腳本在 `tools/`（反組譯、指令／HLE／IOP 匯入清點、GIF 解析、執行緒取樣剖析、和 PCSX2 對照、WAV 分析、GitHub issue 抓取）。

## 十二、只屬於新鬼、換遊戲時要改或拿掉的地方

| 位置 | 內容 | 換遊戲時 |
|---|---|---|
| `examples/dod_runner/main.cpp`（不在建置內） | 新鬼的入口：dod.ini、依位址掛的 hook、換盤、寬螢幕開關、亂數追蹤、高清紋理場景預讀（場景號 0x7E1344） | 當範本，自己寫該遊戲的 `ps2xRuntime/src/runner/main.cpp` |
| `ps2xRuntime/src/lib/Kernel/Stubs/GS.cpp` `sceGsSyncV` | libgraph 紀錄位址不再寫死：`game.ini` 的 `gparam`、`PS2_GS_GPARAM` 或 `setGsGParamAddress()`（原遊戲是 `0x003FD4A0`） | 遊戲的 libgraph 是原生執行時，傳入該遊戲 `sceGsGetGParam` 回傳的位址；沒給就用 HLE 自己的紀錄 |
| pcsx2gs `compat/Bridge.cpp` `ApplyGameFixes` | PCSX2 的逐遊戲修正（`GameIndex.yaml`）原本固定成原遊戲的條目，現在不套用任何一組 | 把該遊戲的條目放進 `gs_options`（`blending=…;half_pixel_offset=…;native_scaling=…;bilinear_upscale=…`） |
| `ps2xRuntime/src/lib/Kernel/EeScheduler.cpp`、`ps2_runtime.cpp` 診斷 | `DOD_PAD_TRACE` 的遊戲位址、`DOD_RAM_DUMP` 範圍、`DOD_VU0_TRACE` 範圍原本是原遊戲的 | 現在是參數：`PS2_PAD_TRACE_ADDRS`、`PS2_RAM_DUMP_RANGE`、`PS2_VU0_TRACE_RANGE`（docs/GAME_PORTING.md）；所有 `DOD_*` 開關也可寫成 `PS2_*` |
| `ps2xRuntime/src/lib/Kernel/Stubs/dod_hd_cg.h`（MPEG.cpp 引用） | 1080p CG 替換：讀執行檔旁 `movies_hd\movies.tsv`（新鬼影片編號） | 沒有 `movies_hd` 資料夾時播放前就回退；不用就設 `DOD_CG_HD_DIR=0` 或拿掉 |
| `ps2xRuntime/src/lib/gs/dod_cg_cadence.h` | 劇情 CG 換幀節奏，靠新鬼產生碼裡的 hook 送資料 | 新遊戲沒有那些 hook；可用 `DOD_CG_CADENCE=keep` 關閉 |
| `ps2xRuntime/src/lib/gs/dod_widescreen.h`＋pcsx2gs `GS/DoDWidescreen.h`、`GSState.cpp` 寬螢幕區塊 | 新鬼的 16:9（世界投影常數在新鬼產生碼裡） | runner 只在 `aspect=16:9` 時送 `widescreen=1`；新遊戲不要開 |
| pcsx2gs `GS/DoDHdStatic.h`、`DoDHdCg.h` | 新鬼高清靜態頁、CG 的 GS 端 | 依新鬼紋理／影片資料；新遊戲沒有對應資源 |
| `ps2xRuntime/CMakeLists.txt` | `dod_branding.rc.in`（圖示資源，現在沒有就略過）、`dod_utf8.manifest`（通用，建議保留） | 自己的圖示放 `src/runner/dod_branding.rc.in` |
| `ps2xRuntime/src/lib/ps2_cheats.[h,cpp]`（`ps2_runtime.cpp`、`ps2_pad.cpp` 呼叫；滑鼠輸入在 `gs/dod_pcsx2_gs.cpp`） | 通用的 F2 遊戲內金手指選單，**選用功能，預設屏蔽（CMake `PS2X_ENABLE_CHEAT_MENU` 預設 OFF，改編入空殼 `ps2_cheats_disabled.cpp`），如有需要可以使用**：項目是從該遊戲自己的 `cheats.ini` 讀入的 RAM 寫入（格式見 `docs/CHEATS.md`）；本倉庫不附任何遊戲的金手指。每次啟動全部關閉 | 靠左面板、滑鼠／鍵盤／手把、跟著畫面大小縮放。改遊戲指令的金手指檔案不支援（重編譯函式不從記憶體讀指令）；需要的話用選用的 F3 修改器（`ps2_trainer.h`，`PS2X_ENABLE_TRAINER` 預設 OFF，見 `docs/TRAINER.md`）在自己產生碼裡加開關 |

另外 `[DoD]` 修正裡有一些是「新鬼先踩到、但依 PCSX2／實機行為修」的（例如 SPU2、IOP 臨界區、VIF1），對其他遊戲同樣有效；若新遊戲出現行為差異，先查 `docs/DoD_RUNTIME_PATCHES.md` 對應列的說明與環境變數開關。

## 十三、2026-11-12 維護：後續移植的通用修正、選用金手指工具、新移植腳手架

做法：把以本基底延伸的三個本地移植樹，各自對照它起步的公開 commit，與公開 `main`（`5e907ef`）逐檔比對內容，只收共用機制；遊戲資料、產生碼、移植專屬掛鉤與診斷都留在各自的移植裡。增量補丁：`patches/PS2Recomp_maint_20261112.diff`。

| 位置 | 內容 | 原因／依據 |
|---|---|---|
| `ps2xRecomp` `types.h`、`config_manager.cpp`、`ps2_recompiler.cpp` | `[general]` 新增 `native = ["名稱@0x位址", ...]`：指定位址的函式即使名稱和 runtime 取代的 SDK 函式相同，也保留為重編譯的原始碼（不受自動名稱綁定、`stubs`、`skip`、J/JAL 重定位降級影響）。只寫名稱會被拒絕；位址找不到函式時 `initialize()` 失敗 | 某遊戲自己的單參數 `SetEventFlag`／`ClearEventFlag`（遊戲記憶體裡的位元陣列）被名稱綁定到 kernel 事件旗標 HLE，遊戲自己的事件狀態因此默默遺失。測試：`native addresses override automatic and explicit SDK stubs` |
| `ps2xRecomp` `control_flow_emitter.cpp` | 在延遲槽位址恢復時，只有確實停在「這個」分支延遲槽的 context（`in_delay_slot && branch_pc == 該分支`）才走該分支的控制流；剛好是別的分支延遲槽的跳轉目標不再被誤導 | 沿用上游 issue #260 的恢復規則，去掉它的誤判 |
| `ps2xRecomp` `ps2_recompiler.cpp`、`function_table_emitter.cpp` | 巢狀在真實函式裡的匯入 `entry_*` 區塊改由完整的擁有者函式派發（取最內層、結果固定），排程器恢復時不會從截斷的區塊掉出去 | 只有合成的 `entry_*` 名稱會讓位；具名函式與 HLE 綁定維持原登錄 |
| `ps2xIOP` `iop_kernel.[h,cpp]`、`iop_emulator.cpp` | `thmsgbx` 信箱：CreateMbx、DeleteMbx、SendMbx/iSendMbx、ReceiveMbx/PollMbx、ReferMbxStatus/iReferMbxStatus，含 FIFO／優先序佇列與等待者、封包環狀連結、KE_* 錯誤碼、刪除／ReleaseWait 喚醒、暫停狀態；`QueryIntrContext` 正確回報中斷／回呼上下文（DMA、guest 回呼、計時器回呼）；執行緒外的 `ReceiveMbx` 會推動真正的 IOP 生產者，不回傳假的空結果 | ps2sdk `iop/system/threadman` 的 `thmsgbx.h`／`thmsgbx.c`、`kerr.h`（`f1ca58a468ea`）。新測試組 `ps2_iop_mailbox_tests`（6 項） |
| `ps2xRuntime` `Kernel/Stubs/MemoryCard.cpp` | 記憶卡檔案描述符依 MCMAN 分配：從 0 起找最低空位、關閉後重用、各自獨立的讀取位置 | 期待第一個檔案拿到描述符 0 的遊戲。擴充 `ps2_runtime_io_tests` |
| `ps2xRuntime` `Kernel/Stubs/Pad.cpp` | libpad HLE 支援震動：`scePadSetActAlign` 檢查並保存致動器對應、`scePadSetActDirect` 驅動小馬達（開關）與大馬達（0–255）、`scePadInfoAct` 回傳 DualShock 2 致動器描述；開關埠與重設時停止馬達 | 走 libpad EE HLE 路徑的遊戲原本沒有震動 |
| `ps2xRuntime` `vu/dod_kzvu.cpp` | `PS2_VU1_CLAMP`／`PS2_VU0_CLAMP`（0..3，預設 1）分別設定 microVU 夾制模式；無效值會報告並維持預設 | PCSX2 GameIndex 對部分遊戲用較強的夾制；VU0 不能沿用 VU1 的遊戲專屬值 |
| `ps2xRuntime` `Kernel/Stubs/GS.cpp`（sceGifPk 關閉封包）、`gs/ps2_gif_arbiter.cpp`、`vu/ps2_vu1_core.cpp`（XGKICK 長度） | GIFtag 的 FLG=3（IMAGE2）在所有解析處都等同 IMAGE：NLOOP 以 qword 計，不是 NREG 組數。GS 前端與 VIF1 解譯器原本就已如此 | 上游 PS2Recomp `e5636981a1`（#384）、PCSX2 `Gif_Unit.h` 的 `GIF_FLG_IMAGE2`；移植上游測試 `GIF FLG=3 (IMAGE2) packet writes host-to-local data like IMAGE` |
| `ps2xRuntime` `ps2_cheats_disabled.cpp`、`ps2_trainer.[h,cpp]`、`ps2_trainer_disabled.cpp`、`CMakeLists.txt`、`build_all.ps1` | **選用金手指工具，兩者預設皆為屏蔽（關閉）狀態，如有需要可以使用：** `PS2X_ENABLE_CHEAT_MENU`（F2，`cheats.ini`）與 `PS2X_ENABLE_TRAINER`（F3，各移植為自己的程式碼掛鉤登錄開關／選項的面板；關閉時查詢是編譯期常數）。`build_all.ps1 -CheatMenu`／`-Trainer` | `docs/CHEATS.md`、`docs/TRAINER.md`；測試 `test_ps2_trainer.py`、`input_readers` 的 `trainer-capture` |
| `tools/new_port.py` | 從光碟映像或開機 ELF 在倉庫外建立移植資料夾：依 SYSTEM.CNF 取出並檢查開機 ELF、`recomp.toml`（已建置 ps2_analyzer 時用它，否則寫含 `native` 的最小範本）、`game.ini`、`port.json`、附確切指令的 `PORT_STEPS.md` | `tests/test_new_port.py`（合成的 ISO9660 映像） |
| `docs/ECOSYSTEM_SURVEY.zh-TW.md` | 30 個相關專案的調查：以內容判定的程式碼繼承關係、三種 IOP 路線（HLE 服務／解譯 IRX／重編譯 IRX）、VU、GS，以及本基底從中採用的部分 | |

## 十四、2026-11-12：執行期載入的程式碼（overlay），選用

生態調查列的第 1 個後續項目。其他專案處理遊戲執行中才載入的程式碼都是遊戲專屬的產生器；本基底的一個下游移植改用「載入位址處的標頭」判斷常駐映像，但位址與標頭格式寫死在 runtime 裡。這次把機制通用化：所有數值都由移植自己的設定提供，預設不登錄任何東西。用法見 [docs/GAME_PORTING.md](docs/GAME_PORTING.md) 第 6 節。增量補丁：`patches/PS2Recomp_overlays_20261112.diff`。

| 位置 | 內容 | 原因／依據 |
|---|---|---|
| `ps2xRuntime` `ps2_overlays.[h,cpp]` | 映像登錄：載入位址、大小、相對載入位址某個位移的 1..256 位元組簽章、該映像的 {guest 位址, 函式} 表與名稱。查詢時以 EE RAM 裡目前的簽章挑選映像（載入位址高的先試，所以大映像範圍內的小映像擁有自己的範圍）。登錄時複製並驗證全部資料（範圍、對齊、排序、名稱不重複），同一載入位址上若有某種 RAM 內容能同時符合兩個簽章就拒絕登錄。被動目錄讓產生碼自行加入，`installCatalog()` 才會啟用。查詢不加鎖，多個 guest 執行緒同時查詢也安全（每個區域的常駐快取每次都重新驗證） | 同一載入位址常有多個映像；只有部分映像才有的簽章（例如共用的魔術字）會派發到錯的映像，所以歧義在登錄時就報錯，不在執行時猜 |
| `ps2xRuntime` `ps2_runtime.cpp`、`runtime/ps2_memory.h` | `lookupFunction`／`hasFunction` 先過內聯的範圍檢查（一次減法加比較；沒登錄時一定不成立）才查登錄。常駐映像擁有整個範圍：不會落回被它覆蓋的主 ELF 程式碼。`loadELF` 一開始就清空登錄。缺函式報告會列出常駐映像。新增 `PS2Memory::getRDRAM() const` | 登錄屬於單一遊戲，和 `loadELF` 會重設的其他設定檔一樣 |
| `ps2xRecomp` `types.h`、`config_manager.cpp` | `[overlay]` 段：`name`、`load_address`、`signature_offset`、`signature_size`（名稱、載入位址、簽章大小必填），選填 `image_size`、`input_format`，原始映像另有 `code_offset`、`code_size`、`bss_size`、`entry`。嚴格驗證，未知鍵視為錯誤 | |
| `ps2xRecomp` `elf_parser.[h,cpp]` | 原始映像：沒有 ELF 魔術字的檔案在記憶體裡呈現為 ELF（資料／`.text`／資料／`.bss`，位於載入位址），既有的函式探索、Ghidra 函式表與 `entry_points` 都照常運作 | |
| `ps2xRecomp` `ps2_recompiler.cpp`、`code_generator.[h,cpp]`、`function_emitter.cpp`、`function_table_emitter.[h,cpp]` | overlay 輸出：命名空間 `ps2x_overlay_<名稱>`、檔名 `<名稱>_*` 並以相對路徑 include，不產生 ELF 啟動碼與密集函式表；`<名稱>_overlay.cpp/.h` 含入口表（與主表相同的入口、恢復點與 stub）、從映像讀出的簽章、`ps2x_register_overlay_<名稱>()` 與目錄項目。簽章必須是映像內已初始化的資料，每個函式都必須在映像範圍內 | 多個 guest 位址與函式名稱都相同的映像能連結進同一個執行檔 |
| `ps2xTest/src/ps2_overlay_tests.cpp`、`tests/overlay_registry_tests.cpp`、`tests/test_overlay_registry.py` | `ps2x_tests` 16 項（登錄、`PS2Runtime` 派發與 `loadELF` 清空、`[overlay]` 解析、原始映像與 ELF 輸入、單檔與逐函式輸出、拒絕的輸入），以及獨立的登錄測試：CTest（MSVC）與 g++ ASan/UBSan 各跑一次，含讓常駐快取不斷換手的多執行緒查詢 | 只用合成的映像與位址 |

## 十五、2026-11-27：跨裝置相容性與 runtime 額外負擔（共用主機服務）

取自某個移植 2026-11-21 的審查與修正（完整說明：[docs/CROSS_DEVICE_OPTIMIZATION.zh-TW.md](docs/CROSS_DEVICE_OPTIMIZATION.zh-TW.md)）。該移植的累積差異裡還夾帶那個移植自己的改動（可重定位模組支援、EE 解譯器、遊戲內選單、貼圖邊緣規則、診斷工具），這些都沒有收進來，留下的每個區塊都先分類過。只在一台電腦上量測（12 執行緒 Alder Lake CPU、獨立顯卡、Windows 10）；舊 CPU（無 AVX）的行為是用 Intel SDE 檢查，不是真實舊 CPU。增量補丁：`patches/PS2Recomp_fixer_compat_perf_20261127.diff`。

| 位置 | 內容 | 原因／依據 |
|---|---|---|
| `kzvu` `CMakeLists.txt`、`shim/unity/KzvuMicroVU.cpp`、`src/kzvu.cpp` | kzvu 不再用 `/arch:AVX2`；兩處明確的 256 位元寫法（`kzvuVu1CodeChanged`、`CopyVf31`）改成 128 位元 SSE4.1 | 沒有 AVX 的 CPU（Nehalem／Westmere）會在靜態初始化時遇到非法指令，第一個 VU1 程式又會再停一次。microVU JIT 仍在執行期選 SSE4／AVX／AVX2；PCSX2 自己的基線就是 SSE4.1 |
| `ps2xRuntime` `ps2_host_cpu.[h,cpp]` | `cpuMeetsBaseline()`：記錄一行 `[cpu]`（型號、核心數、SSE4.1/4.2、有作業系統支援的 AVX、AVX2、FMA、BMI2），缺 SSE4.1 時回報而不是當機。`examples/generic_runner` 會呼叫 | 讀的是 OSXSAVE／XCR0，不只是 CPUID 位元 |
| `ps2xRuntime` `gs/dod_pcsx2_gs.[h,cpp]` | `attach()` 在遊戲執行緒啟動前先在 GS 工作緒開啟 GS，裝置或交換鏈確定建立失敗時退回內建 CPU 光柵與主機端顯示。`PS2_GS_TEST_OPEN_FAIL=1` 模擬失敗。新增 `flips()`、`scale()`、`setOsdLine()` | 開啟失敗以前會讓視窗整個工作階段什麼都不畫 |
| `pcsx2gs` `GSDevice11.cpp`、`GSTextureCache.cpp` | `EndPresent` 對失敗的 `Present` 只記錄一次並附裝置移除原因。`PrepareDownloadTexture` 檢查新建立的貼圖（上游檢查的是擁有者指標的位址，永遠非空），失敗時保留舊貼圖 | 暫存配置失敗卻回報成功，呼叫端會解參考空指標 |
| `ps2xRuntime` `Kernel/Stubs/MPEG.cpp` | FFmpeg 解析器從可重用、尾端補零的副本讀取（`AV_INPUT_BUFFER_PADDING_SIZE`）；MPEG-1/2 切片多執行緒（4 核以上取 `min(4, 核心數/2)`，`PS2_MPEG_THREADS=1` 還原單執行緒）；新增 `mpeg_decode` 計數 | FFmpeg 要求輸入後面有可讀的補位。切片多執行緒輸出逐位元相同；沒有拿 MPEG-HLE 遊戲實測 |
| `ps2xRuntime` `ipu/ps2_ipu.c` | 資料不足的 IDEC 從上一個 macroblock 邊界繼續，不再從第一個重新解整個畫面；IDCT 跳過全零係數列（運算與順序相同）。`PS2_IPU_IDEC_RESTART=1`／`PS2_IPU_IDCT_REF=1` 還原舊路徑 | `DOD_PERF` 下每 16 MiB 的 FNV-1a 輸出雜湊，到 352 MiB 的每個里程碑都與舊路徑一致；量測的 CG 上 IPU 時間約減半 |
| `ps2xRuntime` `ps2_host_os.[h,cpp]` | `configureHostProcess()`（關閉 EcoQoS 節能降頻）、`setCurrentThreadRole()`（4 個以上邏輯 CPU 時 EE 與 GS 執行緒高一階，`PS2_THREAD_PRIORITY=0` 維持一般；GS 執行緒有名稱）、`installCrashHandler()`（`logs\crash-<時間>.dmp` 加一行 `[crash]`，保留最新 4 個）、`gpuReport()`／`autoScaleCap()`（內顯 2 倍、獨顯 4 倍；測試用 `PS2_GPU_TIER`） | 12 個背景程式滿載時，提高優先權讓遊戲維持 30 幀/秒，一般優先權則掉到 13-18 |
| `ps2xRuntime` `ps2_host_report.[h,cpp]` | 效能顯示列（`30 fps (60 fields/s) | EE 48% | GS 10% | D3D11 3x`）與診斷 zip（摘要、執行記錄、GPU 記錄、設定檔、最新崩潰傾印；絕不含存檔）。移植呼叫 `setOverlay()`／`exportDiagnostics()` 才啟用；測試用 `PS2_PERF_OVERLAY=1` | 一張截圖就能分辨 CPU 不夠、GPU 不夠還是遊戲本身慢 |
| `ps2xRuntime` `ps2_runtime.cpp`、`EeScheduler.cpp`、`ps2_memory.cpp`、`dod_vif1_unpack.h`、`gs/ps2_gif_arbiter.cpp`、`ps2_runtime_macros.h`、`CMakeLists.txt` | 行為不變的熱路徑減負：直接派發命中時只查一次表；每次呼叫都有保護的 static 改成普通 static；越界例外移到內聯之外；環繞的 RAM 存取移到內聯之外；VIF1 UNPACK V4-32（無遮罩、無 STMOD）改成 16 位元組複製；沒有 A+D 暫存器的 PACKED GIF tag 整段跳過。`ps2_runtime` 用 LTCG 連結（`PS2X_RUNTIME_LTCG`，預設開），runner 加 `/GS-` 與 16 MB 堆疊 | 用 VIF1 差異測試（3,000,000 次）與堆疊框大小掃描檢查；強制內聯試過後捨棄（最大函式的框大小加倍，預設堆疊會溢位） |
| `tools/perf/` | `thread_cpu_sample.py`、`thread_profile.py`（搭配連結器 map 做 RIP 取樣）、`cpu_cap.py`（弱機 CPU 上限）、`isa_scan.py`、`frame_sizes.py` | 與遊戲無關的量測工具；用法見指南 |

未涵蓋：真實的無 AVX 或內顯機器、MPEG-HLE 播放，以及其他遊戲的行為。指南列出開關與新移植的檢查清單。
## 十六、2026-11-27：VCALLMSR 與 VU 記憶體視窗（硬體語意）

移植某個遊戲時發現的兩個 EE 端缺陷，已對照 EE 手冊與 PCSX2 檢查。兩者都是硬體行為，與任何遊戲無關。增量補丁：`patches/PS2Recomp_vu_window_vcallmsr_20261127.diff`。

| 位置 | 內容 | 原因／依據 |
|---|---|---|
| `ps2xRecomp` `vu_translation_helpers.cpp` | `VCALLMSR` 從 CMSAR0 啟動 VU0 微程式（`(ctx->vu0_cmsar0 & 0x1FF) << 3`）。產生碼以前讀的是 `ctx->vi[27]` | VCALLMSR 唯一的編碼指名 VI27，在 CTC2/CFC2 編號裡就是 CMSAR0（EE Core Instruction Set Manual；PCSX2 讀 `VU0.VI[REG_CMSAR0]`）。`ctx->vi[]` 只有 VI0..VI15，舊寫法讀到陣列之外，從不相干的位址啟動 VU0。測試 `VCALLMSR starts VU0 at CMSAR0` |
| `ps2xRuntime` `runtime/ps2_address.h` | 特殊位址範圍涵蓋四塊 VU 記憶體，從 VU0 微記憶體 `0x11000000` 到 VU1 資料 `0x1100FFFF`。舊範圍從 VU0 資料開始、到 VU1 微記憶體結尾為止 | 產生碼對 VU1 資料記憶體（與 VU0 微記憶體）的寫入走了 RAM 快速路徑，被遮罩寫進 RDRAM，永遠到不了 VU1。測試 `generated stores treat the whole VU window as special and reach VU1 data`（邊界、KSEG1 別名、128 位元寫入落在 VU1 資料而不是 RDRAM） |

同一個移植的 VIF1 飛行記錄器與其他診斷工具沒有收進來。

## 十七、2026-11-27：IOP 模組入口的 WaitEventFlag 與單一 sysmem/loadcore 記憶體池

後來的移植裡的兩個 IOP 修正（第一個已在不同移植間移植過）。增量補丁：`patches/PS2Recomp_iop_arena_waiteventflag_20261127.diff`。兩者都有合成 IRX 映像的 IOP 測試涵蓋；都還沒有在本基底上跑過任何遊戲。

| 位置 | 內容 | 原因／依據 |
|---|---|---|
| `ps2xIOP` `iop_kernel.[h,cpp]`、`iop_emulator.cpp` | 從模組入口常式（同步呼叫、沒有 IOP 執行緒可暫停）呼叫的 `WaitEventFlag` 會等工作執行緒與傳輸中斷，不再立刻回傳 `-418`：`SetEventFlag`、`DeleteEventFlag` 會喚醒呼叫端，旗標位元在通知當下就擷取，等待超過一個 IOP 秒就逾時並記錄，其他執行緒這段時間執行的指令數會還給入口的指令額度 | 等待工作執行緒的啟動常式會被放棄（或看到 `EVF_NOT_READY`）。測試：同一個時間片內先設後清、等待時刪除、忙碌的工作執行緒（約 370 萬條指令） |
| `ps2xIOP` `iop_memory.[h,cpp]`、`iop_sysmem.cpp`、`iop_module_loader.[h,cpp]`、`iop_emulator.cpp` | 載入的 IRX 映像與 `AllocSysMemory` 共用同一個 IOP 記憶體池：`0x00010000..0x001F0000`（1,920 KB；以前堆從 `0x00120000` 開始，模組區用不到、配置上限只有 832 KB）。可重定位模組從池中取得空間，`stopModule` 會釋放；固定位址的模組預留自己的空間。`AllocSysMemory` 模式 1（ALLOC_LAST）從頂端配置，配置／釋放／查詢都會正規化 KSEG0 位址，`QueryTotalFreeMemSize` 回傳總量（不是最大連續塊），大小運算不會繞回 | 真實 IOP 上載入的模組與 sysmem 配置共用同一個池。**這會改變所有遊戲得到的 `AllocSysMemory` 位址**；依賴舊配置的移植要自己檢查。測試：ALLOC_FIRST/LAST/ADDR、KSEG0、碎片化、超大與無效模式、可重定位 IRX 之後配置超過 1.3 MB、`stopModule` 歸還空間 |

沒有收進來：同一份來源補丁的 VBlank handler 保護。本基底的 `iop_vblank` 沒有遞送 handler（只實作 Wait 系列），在把遞送機制另外移植進來之前沒有東西可保護。

## 十八、2026-11-27：VIF1 V3-32 上傳路徑、位址檢查、執行結果、MPEG ingress 上限

從 DoD 與 Onimusha 3 兩個移植樹對照本基底的分類結果裡挑選（它們多數差異是本基底已經往前走了，或是遊戲內容；下表之外較大的項目是刻意留下的）。增量補丁：`patches/PS2Recomp_vif_hostsvc_20261127.diff`。

| 位置 | 內容 | 原因／依據 |
|---|---|---|
| `ps2xRuntime` `dod_vif1_unpack.h` | 帶遮罩位元的 UNPACK V3-32，當每個 MASK 列的 XYZ 都沒遮罩（略過模式、STMOD 關）：每個向量複製 12 位元組，W 來自資料，或依選擇取 ROW、COL | 與一般迴圈相同的位元組、位址與寫入週期步進；VU1 頂點資料流會用到。`tools/diag/vif1_unpack_diff` 新增 `v3` 模式專打這條路徑（隨機遮罩幾乎不會讓 XYZ 全未遮罩）：3,000,000 次聚焦測試全部相同，刻意改錯 W 來源在第 110 次就被抓到 |
| `ps2xRuntime` `runtime/ps2_address.h` | `Ps2IsSpecialAddress` 先判斷是否低於 32 MB | 所有特殊區域（BIOS、暫存記憶體、I/O、GS 暫存器、VU 視窗、kseg2/3）都在 RAM 之上，結果不變。測試 `special-address RAM early-out keeps the full classification` 在整個 4 GB 空間與各區域邊界上和完整分類比對。不強制內聯（見 `ps2_runtime_macros.h` 的說明） |
| `ps2xRuntime` `PS2Runtime::executionFailed()`、`generic_runner` | 一次執行遇到 guest 例外或執行了映像裡沒有的函式（即使缺函式政策是繼續）就為真；通用 runner 此時以 1 結束 | 被捕捉的 guest 例外以前會被當成成功結束回報給 shell。把「執行到缺失目標」視為失敗是一種政策選擇；想要舊行為的移植忽略這個存取函式即可。沒有自動化測試涵蓋 |
| `ps2xRuntime` `dod_mpeg_dma_ingress.h`、`dod_to_ipu_dma.h` | MPEG DMA ingress 上限的 `capacity()` 與 `DOD_MPEG_INGRESS_KB`（64..8192）；CH4 蒐集使用與佇列相同的上限。預設仍是 2 MB | 有個移植需要 384 KB 上限，讓影片函式庫停掉整個環的 CH4 並只送下一張圖需要的資料；那是個別遊戲的發現，所以只取機制 |

看過但沒收：雙人輸入與逐玩家震動（約 600 行，必須重新併入本基底的輸入模型）、遊戲內選單（依賴較新的 GS 選單表與雙人輸入）、EE 停滯監看的 IOP 領先上限（與本基底的設計相反，頂多做成選用政策）、延遲 VIF1 鏈的記憶化（只有效能，它的差異測試在該移植裡）、各移植專屬的診斷。

## 十九、2026-11-27：IOP 領先上限（選用）與延遲 VIF1 鏈記憶化

第十八節「沒收」清單裡後來又收進來的兩項。增量補丁：`patches/PS2Recomp_iop_lead_vif_memo_20261127.diff`。

| 位置 | 內容 | 原因／依據 |
|---|---|---|
| `ps2xRuntime` `ps2_iop_lead.h`、`ps2_runtime.cpp`（EE 停滯監看） | `DOD_EE_STALL_WATCHDOG=capped`：EE 執行緒被卡住時，IOP 最多只能比 EE 領先一個 NTSC 場（4,920,115 個 EE 週期），不再無上限跟著真實時間線跑。**預設關閉**；`0` 仍是停用監看，預設行為不變 | 預設情況下被卡住的 EE（讀碟、編譯著色器）不會讓聲音佇列斷糧，但停滯期間 IOP 會遠遠跑在 EE 前面，把語音或音樂綁在 EE 畫面上的遊戲可能漂移（有個移植看到長時間載入之後語音比事件動畫早）。上限是用「停滯超過聲音佇列時可能出現的聲音空檔」換掉這個漂移。哪種取捨正確是個別遊戲的發現，所以做成開關。`host_timing_tests` 的 `iop-lead` 案例涵蓋上限、接近 `UINT64_MAX` 時不繞回的運算，以及自訂上限 |
| `ps2xRuntime` `ps2_memory.cpp`、`ps2_vif1_interpreter.cpp` | `dodVif1Ensure` 回傳尚未複製的第一個區段在鏈中的偏移（或 `UINT32_MAX`）；`processVIF1Data` 記住它，低於它的位元組不再重複詢問 | 直譯器每個指令都會詢問；那個移植在一段遊玩擷取中量到詢問次數從 1,200,719 降到 164,538。區段仍然只在第一次需要資料時才複製，所以「標籤之間的 GS 中斷看得到新資料」這個不變量不變。新測試 `VIF1 chain data is read when its tag is reached, not when the chain starts`（第一個封包之後由回呼改寫第二個 DIRECT 封包的來源 RAM）：這次改動前後都通過，用 `DOD_NOLAZY=1` 則失敗，所以確實守住延遲複製。詢問次數沒有在這裡重新量測 |

## 二十、Phase 0 建置預設值與 IOP 測試（2026-12-07）

- MSVC Release 的 runtime 與 runner 採用 SSE4.1 基線。`ReleaseMode.cmake` 只在明確指定
  `-DPS2X_ENABLE_AVX2=ON` 時加入靜態 `/arch:AVX2`，預設為 OFF。`tests/CMakeLists.txt` 的獨立邊界測試也採用相同基線。
- `PS2X_RUNTIME_LTCG` 控制 `ps2_runtime` 的 Release IPO 與 runner 連結時的 `/LTCG`。在 Ninja 和 Visual Studio 中，
  runner 的產生碼編譯單元均不帶 `/GL`。
- `ps2xIOP/CMakeLists.txt` 將 `ps2_iop_sif_dma_intr_tests` 納入 CTest，也讓既有的 `build_all.ps1` 自動執行它。
  十個案例涵蓋 DMA 回傳值、回呼順序、呼叫端狀態保存及無效傳輸的拒絕行為。

以 MSVC 19.44 和 Windows SDK 10.0.26100.0 建置，AVX／AVX2 原始命中數為 `vfs_boundary` 18／14、
`overlay_registry` 7／6、`ps2_iop_sif_dma_intr_tests` 48／41、`ps2EntryRunner` 154／117。逐位址核對後，
405 筆都有守衛，涵蓋 STL 演算法、SDK 的寬字元記憶體函式，以及編譯器在 IOP CDVD 和 raylib Vorbis 解碼器產生的 AVX2 分支。
四個 EXE 的 FMA 命中皆為零。

隨附原始碼的變更收錄於 [PS2Recomp_phase0_isa_ioptest_20261207.diff](patches/PS2Recomp_phase0_isa_ioptest_20261207.diff)。

## 二十一、Phase 1A 記憶卡存檔耐久性（2026-12-07）

libmc HLE 沿用 `mc0/`、`mc1/` 目錄。可寫的檔案描述符會先修改同目錄的暫存檔。
`sceMcFlush` 將完整內容寫入磁碟並原子替換存檔，保留描述符的讀寫位置。
關閉仍有修改的檔案時會同步並重新命名暫存檔。在替換前中斷程序，仍可讀取原存檔。
主機路徑支援 Unicode，遊戲列舉目錄時看不到暫存檔。

每個連接埠會在首次修改時取得卡片目錄旁的作業系統鎖。其他程序可以讀取卡片，寫入則收到
`sceMcResDeniedPermit`，直到持有者釋放鎖。更換卡片根目錄或結束 libmc 時會提交待寫資料並釋放舊鎖。
`PS2_MC_LOCK=0` 可停用寫入互斥。

修改既有資料前，非空的卡片會備份到 `mc0.backups/mc_YYYY-MM-DD_HH-MM-SS/`，第二埠採用相同配置。
執行階段會比對相對路徑與檔案內容，略過與最新快照相同的狀態，保留最近十份備份。預設間隔為 900 秒。
`PS2_MC_BACKUP_INTERVAL_SEC=0` 會在每次修改時檢查，`PS2_MC_BACKUP=0` 可停用備份。
主機端 CTest 涵蓋 Unicode 路徑、替換受阻、子程序在重新命名前中斷及跨程序鎖。執行階段測試涵蓋 libmc 呼叫流程。

原始碼變更收錄於 [PS2Recomp_phase1a_mc_durability_20261207.diff](patches/PS2Recomp_phase1a_mc_durability_20261207.diff)。

## 二十二、Phase 1B WSOLA 音訊時間伸縮（2026-12-07）

模擬持續降速時，主機端的 SPU2 輸出會延展 48 kHz 立體聲音訊。WSOLA 最低可在五分之一原速維持音高。
回到原速時，管線會逐位元複製重採樣後的樣本。當佇列至少有 40 ms 音訊、播放速率至少為 0.995 時，
64 抽頭加窗 sinc 濾波器可補償 ±0.5% 的時鐘漂移。IOP 執行緒同時提交樣本與計時資料，音效裝置的回呼可直接讀取管線。

開啟串流前設定 `PS2_AUDIO_STRETCH=0` 或 `DOD_AUDIO_STRETCH=0`，即可使用原有環形佇列、100 ms 預存及緩衝耗盡時的淡出。
`DOD_AUDIO_LINEAR=1` 可切換為線性插值。WAV 錄製、靜音與音訊追蹤沿用原有取樣位置。伸縮期間，每五秒的統計與音訊追蹤
會顯示播放速率、佇列深度、緩衝耗盡次數及丟棄的輸入幀數。

三組離線 CTest 涵蓋 DSP 逐樣本一致性與音高、虛擬時間下的停頓與速度控制，以及正式 sinc 到 WSOLA 路徑上的時鐘漂移、
半速播放和恢復原速。原始碼變更收錄於 [PS2Recomp_phase1b_wsola_audio_20261207.diff](patches/PS2Recomp_phase1b_wsola_audio_20261207.diff)。

## 二十三、Phase 1C 主機端工具（2026-12-07）

SDL 與 raylib 將每支搖桿的圓形行程映射到 PS2 類比輸入範圍，斜向推到底時兩軸均能抵達端點。
設定 `PS2_STICK_SQUARE=0` 可採用線性映射。

診斷 ZIP 的文字與崩潰訊息中的傾印路徑會將使用者家目錄縮寫為 `~`。Windows 支援 UTF-8 使用者名稱、
8.3 短路徑及 Git Bash 路徑。二進位傾印保留原始位元組，超過單檔上限 256 MiB 時略過。啟動前設定 `PS2_LOG_FULL_PATHS=1` 可顯示完整路徑。

畫面節奏預設關閉。每次載入時，`PS2_PACE=30`、`20`、`15` 分別指定每張畫面間隔兩、三、四次垂直空白。
預設依 DISPFB1/2 變更辨識畫面，附加 `copy` 則偵測以 PACKED A+D 的 FRAME 寫入目前顯示的緩衝區。
EE 在安全切換點延後執行，保留暫存器。遊戲查詢該執行緒時會看到就緒或暫停。IPU 解碼工作的四次刷新寬限期
可維持影片播放節奏。設定值無效或缺省時關閉節奏控制。上述三項設定在 `PS2_` 值缺省或為空時均採用相應的 `DOD_` 值。

記憶卡備份目錄在 Windows 遇到分享衝突或拒絕存取時，會以 50 毫秒間隔嘗試，最多 20 次。
POSIX 重新命名後會同步父目錄。原始碼變更收錄於
[PS2Recomp_phase1c_host_utils_20261207.diff](patches/PS2Recomp_phase1c_host_utils_20261207.diff).

## 二十四、Phase 2A 離線光碟與 CHD 工具（2026-12-07）

`python -I tools/new_port.py --disc image.chd --out <移植目錄>` 與原有的 `--iso` 均可讀取 ISO、2048 或 2352 位元組的 BIN、CUE、CISO v1/v2 和 CHD v5。
工具直接讀取映像內的開機 ELF，在 `port.json` 記錄 `disc_format` 與原始路徑，並將原始路徑寫入 `game.ini`。執行階段的容器支援屬於 Phase 2B。

`python -I tools/iso_extract.py <光碟> <目錄> <位元組上限> [路徑前綴 ...]` 可擷取 DVD9 的兩層檔案。
兩層出現同名路徑時，第 0 層保留原路徑，第 1 層的副本放在 `layer1/`。若光碟已有這個目錄名，工具會加上底線避開衝突。
路徑前綴比對原始 ISO 路徑。`python -I tools/ps2_disc_toolkit/cli.py --help` 列出檢視、擷取與驗證指令。
PS2PACK 封裝功能使用明確指定的相容執行器與已擷取的光碟目錄。

以 `cmake -S tools/chdunpack -B build/chdunpack` 和 `cmake --build build/chdunpack --config Release` 可單獨建置 C++20 解包器。
Visual Studio x64 的邊界測試建置也會產生 `build/boundaries/chdunpack/Release/chdunpack.exe`。
`chdunpack [--jobs N] input.chd output.iso` 可匯出 DVD 或 CD 的第一條資料軌。
兩個讀取器皆支援未壓縮、zlib、LZMA、Huffman、FLAC、Zstandard、cdzl、cdlz、cdzs、cdfl。
Python 隨附純 Python Zstandard 解碼器。讀取壓縮映像時會驗證區塊索引和所讀區塊的 CRC，原生 DVD 匯出還會核對映像內提供的原始 SHA-1。
使用父映像的 CHD 須先轉為獨立映像。

CTest 涵蓋原始 deflate、Zstandard 與 CLI 錯誤處理。Python 測試使用已建置的解包器，逐位元組核對各種 DVD 編碼，
以及兩種 CD 資料模式與尾端音軌的合成樣本。

## 二十五、Phase 2B 執行階段共享光碟讀取（G4b，2026-12-07）

EE 與獨立執行緒上的 IOP 共用 `cdImage` 掛載的 `Ps2DiscImage`。ISO、2352 位元組 BIN、CUE、採用未壓縮或
原始 deflate 區塊的 CISO v1/v2，以及獨立 CHD v5，均以 2048 位元組邏輯扇區讀取。CUE 與 CD CHD 掛載第一條資料軌。
CISO v2 若含 LZ4 壓縮區塊，掛載會回報錯誤。CHD 支援未壓縮、zlib、LZMA、Huffman、FLAC、Zstandard 及四種 CD 編碼。
讀取時同步解碼所需區塊，檢查壓縮索引與區塊 CRC。共享 LRU 快取預設為 8 MiB，單一區塊超過上限時可保留該區塊。
換片或退片會關閉舊映像並清除舊檔案登錄。

DVD9 的兩層各有目錄索引。搜尋優先使用指定層，單層獨有的路徑也能從另一層找到。EE 與 IOP 均回傳絕對 LBN，
並可查詢第 1 層起點。未掛載映像時可從 `cdRoot` 讀取散裝檔案。六項 `disc-*` 邊界測試涵蓋扇區內容、損壞資料、
Unicode 路徑，以及跨過 4 GiB 的稀疏 DVD9。EE 與 IOP 整合測試另涵蓋客體 CDVD 呼叫與換片。

## 二十六、Phase 2C 新移植專案的離線 PNACH 修補（G5，2026-12-07）

`python -I tools/pnach.py crc <光碟或 ELF>` 會計算 PCSX2 使用的八位十六進位 ELF CRC。ISO、BIN、CUE、CSO 和 CHD
均依 SYSTEM.CNF 的 BOOT2 讀取開機程式。`sections patch.pnach <光碟或 ELF> --json` 可列出區段資訊、支援行數、
略過原因、寫入位置及檔名 CRC 不符警告。

```text
python -I tools/new_port.py --disc disc.chd --out ../port --pnach local.pnach --pnach-section "Option"
python -I tools/pnach.py apply boot.elf patched.elf --runtime-list writes.txt --section "Option" local.pnach
python -I tools/pnach.py export-cheats local.pnach --elf boot.elf --out cheats.ini
```

頂層修補一律套用，可重複指定本機檔案與具名區段。工具會修改 ELF 內的載入區段、將可執行 BSS 寫入檔案，並為原載入範圍外的
程式碼建立可執行區段。16 位元 E 碼可依修補檔本身設定的常數判斷條件。若同一變數控制兩個指令字，工具會寫入預設指令，
使用 `--runtime-list` 時另產生同目錄的 `toggles.txt`。切換另一個指令字需要執行階段支援。其餘無法判定的條件會略過並回報。

`new_port.py` 將原始 ELF 保存在 `game/<elf>.orig`，分析器與重編譯器使用修補版。`port.json` 記錄原始 CRC、兩份 ELF 的
SHA-1、本機修補檔路徑、選取的區段與寫入筆數。BSS 擴充與新增程式碼欄位以區段數計算。含資料寫入或不可執行 BSS 時會自動
產生 `cheats.ini`，加上 `--pnach-cheats` 可匯出所有選取的寫入。以 `-DPS2X_ENABLE_CHEAT_MENU=ON` 建置後，
在 F2 選單勾選所需項目。每筆 64 位元資料拆成兩筆小端序 u32。每項最多 64 筆，超過時會拆成多個勾選項。標題也計入
512 項的總上限。詳見 [F2 選單格式](docs/CHEATS.md)。

獨立使用 `export-cheats` 會涵蓋全部區段，也可用 `--section` 篩選。提供 `--elf` 時會匯出 RAM 與資料寫入，
並提示需要 `apply` 的程式碼。省略 `--elf` 或加上 `--all` 可匯出所有可用寫入。
只有 `fetch <光碟或 ELF> [--out DIR] [--json]` 會使用 HTTP。從倉庫外執行時，預設寫入目前目錄下的 `pnach_patches`。
`PS2_PNACH_REPO` 可指定鏡像站，`PS2_PNACH_TREE_URL` 可另指定檔案索引。結束碼 0 為成功，1 為查無修補檔，
2 為輸入或網路錯誤。

## 27. 第 3A 階段 VU0 微程式後端（Y1，2026-12-07）

啟動器選用任一 PCSX2 VU1 後端時，VCALLMS 與 VCALLMSR 預設交由 microVU0 執行。VU1 選用 builtin 時，
VU0 也預設為 builtin。可用 `PS2_VU0_BACKEND` 獨立選擇 `microvu`、`interp`（PCSX2）或 `builtin`（PS2Recomp）。
每次安裝後端都會重新讀取環境變數，無效值會在 stderr 顯示警告與採用的預設值。
`PS2_VU0_CLAMP` 和 `PS2_VU1_CLAMP` 各自接受 0 到 3，兩者的預設值均為 1。

兩個 kzvu VU0 後端都同步執行 VCALLMS，越過 M-bit 暫停，直到執行 E-bit 延遲槽、遇到 FBRST 啟用的 D/T 停止條件，
或用完 2²⁴ 週期預算。每次呼叫從當前 EE 執行緒讀取 COP2 暫存器和 VIF0 ITOP，結束時將 R 寫回四個分量，
供排程器切換執行緒。兩個 VU 都使用 kzvu 時，VU0 暫存器視窗可直接存取 VU1 暫存器。
VIF0 MPG 支援分段 FIFO／DMA 上傳，跨越 4 KiB 時從位址零繼續。MPG 或 EE 改寫微程式後，下次呼叫會重新驗證已編譯程式碼。

掛接或卸除外部 VU 緩衝區會保留內容。`dodKzvuUninstall` 讓兩個 VU 回到執行期管理的記憶體與內建後端。
VU1 微程式快取雜湊依 CPUID leaf 1 ECX 第 25 位元選擇 AES；缺少 AES-NI 的 SSE4.1 CPU 使用 128 位元整數雜湊。
microVU 只在 CPU 與作業系統皆支援時使用 AVX。硬體行為依據固定版本 `646df006a4` 的 PCSX2 VU 與 VIF 原始碼。

## 28. 第 3B 階段 SIO2 記憶卡與雙手把（Y2，2026-12-07）

將 `PS2_SIO2_MC0` 或 `PS2_SIO2_MC1` 設為映像檔路徑即可掛載對應卡槽。兩槽預設皆為空，HLE 記憶卡服務繼續使用原有資料夾。
SIO2 支援 8 MiB 記憶卡，每頁含 512 位元組資料及 16 位元組備用區，檔案大小為 8,650,752 位元組。
新卡在記憶體中以擦除狀態啟動，首次存檔時建立檔案。唯讀的 `ps2x::iop::mcfs::Card` 亦可讀取移除備用區的已格式化映像，
並在尋找檔案時檢查 FAT 鏈及目錄範圍。

每張卡都以同目錄的鎖檔獨占使用。最後一次寫入經過 50 次 VBlank、IOP 重設或關閉時會原子寫入。
如有有效備份，會保存損壞的原檔並還原最新的有效備份；大小正確的損壞映像仍可供客端讀取完整頁面。
其他無法使用的映像改用同目錄的 `<stem>.fresh.ps2`。鎖檔忙碌或替代映像亦損壞時，卡槽保持空白。
崩潰存檔 API 將資料寫入 `<stem>.crash.ps2`。例行備份保存在 `<stem>.backups/`，保留最近十份、與最新一份去重，
預設間隔 900 秒。`PS2_MC_BACKUP_INTERVAL_SEC` 可調整間隔，`PS2_MC_BACKUP=0` 可關閉例行備份。
當待寫映像的 ECC 或格式異常時，仍會先保全上一份有效檔案。

一號手把保留鍵盤操作。第二支 SDL 或 raylib 手把具有獨立的按鍵、搖桿、模式及震動輸出。
無視窗測試可設 `PS2_PAD2_CONNECTED=1` 模擬接上中立狀態的二號手把。`PS2_PAD_LOG=1` 可依埠記錄命令及按鍵、模式變化。

## 29. Phase 4A SIF 完整性、CDVD/CDVDFSV/ROMVER/ROMDIR 與 VU MAX/MIN 修正（Y3，2026-12-07）

- **SIF 完整性與 Scratchpad 邊界安全**：`PS2IopHostAdapter::guestRange` 與 EE `SifCallRpc` 接受合法的 EE Scratchpad 位址範圍
  （`[0x70000000, 0x70004000)` 與 `0xF0000000` 別名），並嚴格拒絕跨過 16 KiB 邊界的區間。實作 IOP `sifcmd` #16
  （`sceSifCallRpc`）經 `IopHost::callEeRpcServer` 呼叫 EE 端已註冊之 RPC 伺服器（同步模式於 EE 執行緒直接執行，多執行緒
  IOP 模式透過 posted-work 佇列與條件變數安全轉交 EE 執行緒，並在關閉時安全喚醒），回寫回覆資料並排程 `endFunc(endParam)`。
  未綁定時 `sceSifBindRpc` 會清除過期的 `buff`/`cbuff`/`server`；EE `SifCallRpc` 改以每客戶端 NOWAIT token 與重疊深度計數，
  避免重疊呼叫彼此誤清狀態。
- **CDVD / CDVDFSV / ROMVER / IOPRP ROMDIR**：新增共用純函式 `ps2x::iop::formatPs2ClockJst`（完整 UTC+9 日本時間跨日、
  月底、閏年與跨年進位），統一套用於 EE `sceCdReadClock`、IOP `cdvdman` #24/#51 與 `CDVDFSV`。補齊 IOP `cdvdman`
  串流（`56..61`）、`sceCdTrayReq`、`sceCdStop`、`sceCdRI`、`sceCdRM`、`sceCdPause`、`sceCdBreak`、`sceCdGetReadPos`、
  `sceCdPowerOff`、`sceCdPOffCallback` 與遺漏之 `sceCdSC` 控制碼，以及 EE `sceCdRM`／`sceCdRI`。新增選用 HLE `CDVDFSV`
  服務（`0x80000592..59C`，僅於載入 `CDVDFSV` 且未由實體 IRX 接手時生效），具分塊記憶體上限保護、DVD9 雙層搜尋與
  `(banks - 1) * (buf / banks)` 之 `sceCdStStat`。`PS2RomDevice` 依標準 Sony 區碼前綴（若 ELF 無前綴則退回光碟 `SYSTEM.CNF`
  之 `BOOT2`）決定預設 `rom0:ROMVER` 區域位元，且顯式 ROM profile 仍優先覆寫。新增 `ps2x::iop::romdir` 診斷解析器，
  於 `sceSifRebootIop`／`sceSifResetIop` 記錄 `IOPRP` 模組清單與 `IOPBTCONF`。
- **VU1 直譯器 `MAX`／`MINI` 整數符號大小比較**：六個 `VU1Interpreter` 指令（`MAXbc`、`MINIbc`、`MAXi`、`MINIi`、
  `MAX`、`MINI`）改以未正規化的原始 32 位元符號大小整數順序比較，與硬體及 `ps2_vu_max_ps`／`ps2_vu_min_ps` 一致，正確處理
  exponent=255、次正規數、`+0.0`/`-0.0` 與雙負數比較。

## 30. Phase 4B 遺漏 PC 收集、離線探索工具與多 ELF `LoadExecPS2`／`ExecPS2`（Y4，2026-12-07）

- **去重遺漏 PC 記錄（`PS2_MISSES_FILE`／`--misses`）**：`PS2Runtime` 於建構時讀取一次 `PS2_MISSES_FILE`（未啟用時對熱路徑
  零 `getenv` 與零 I/O 開銷），並提供 `setMissesFile`、`missesFile` 與 `flushMissesFile`；`examples/generic_runner` 新增
  `--misses <path>` 與 `game.ini` 的 `misses` 鍵。命中未重編譯目標 PC 時立即附加寫入首次紀錄（`0x<pc> caller=0x<ra>
  source=0x<src> module=<overlay|-> hits=1`），確保逾時或當機探索仍保留已發現 PC，最多去重記錄 16,384 筆 `(module, pc)`，
  並在結束或 flush 時輸出排序與完整命中次數表。
- **中立 `PS2_RAM_DUMP*` 別名與離線工具 `tools/explore_capture.py`**：支援 `PS2_RAM_DUMP`、`PS2_RAM_DUMP_CALL`、
  `PS2_RAM_DUMP_RANGE` 作為舊有 `DOD_RAM_DUMP*` 的中立別名。新增純標準庫工具 `tools/explore_capture.py`，提供 `run`
  （限時啟動 runner 並收集日誌、`PS2_MISSES_FILE`、選用 `PS2_PAD_BOOT_SEQUENCE` 與 RAM 傾印）、`merge-misses`（跨次執行
  合併並輸出 text／JSON／TOML `entry_points`）與 `inspect-ram`（計算 SHA-256、挑選非零簽章區段、選用 MIPS `addiu $sp`
  函式序言掃描並輸出 `[overlay]` TOML 範本）。
- **多 ELF 系統呼叫 `LoadExecPS2`（`0x06`）與 `ExecPS2`（`0x07`）**：新增 `PS2Runtime::execPs2Elf`、`PS2Runtime::execPs2Entry`
  與 `EeScheduler::resetForExec`（保留單調遞增的 `eeCycle`／`vsyncTick`，清除舊執行緒／同步物件／處理常式，並以 exec 世代計數器
  保護 `catch (const EeDispatcherTransfer &)`，避免 VU0 儲存寫入已釋放之舊執行緒狀態）。`LoadExecPS2` 先從共用光碟映像或 VFS
  完整驗證 ELF32 MIPS 標頭與所有 `PT_LOAD` 邊界、拒絕 `rom0:` 且驗證失敗時不覆寫既有 EE RAM；驗證通過後清除使用者 RAM
  `[0x00080000, PS2_RAM_SIZE)`、載入區段與歸零 `.bss`、重設客端堆積、將 `argc`/`argv` 封送至核心保留區 `0x00002000..0x00004000`，
  並保留已註冊的 `ps2_overlays` 讓重編譯後的次要 ELF 無縫分派。兩個系統呼叫均已接入 `Dispatcher.cpp` 與 `PS2_SYSCALL_LIST`。

## 31. Phase 4C CI 強化與離線優先 `ps2autotests` 測試框架（Y5，2026-12-07）

- **離線優先 `tools/run_ps2autotests.py` 測試框架**：新增純標準庫、完全遊戲中立的 `unknownbrackets/ps2autotests`
  測試驅動器（ISC，鎖定版本 `97469ffbed8631277b94e28d01dabd702aa97ef3`）。支援本地探索（相容上游 `tests/**/*.elf`
  與扁平 `<name>/TEST.ELF` 目錄結構）、顯式 `--fetch` 下載選項（預設零網路連線）、彈性 `--runner`／`--runner-arg`／
  `--runner-cmd` 執行樣板、擷取 `-- TEST BEGIN` 至 `-- TEST END` 並過濾執行期診斷訊息、對照 `.expected` 產生
  unified diff 與 `PASS`／`DIFF`／`HANG`／`FAIL` 分類，以及 `--known-diff`、`--reclassify`、`--summary`（輸出
  `summary.md`、`result.json`、`test.diff`）與 `--no-fail`，並由 `tests/test_ps2autotests.py` 離線驗證。
- **CI 工作流程擴充（`.github/workflows/neutral-base.yml`）**：保留既有 `headless`、`windows-gs`、`windows-boundaries`，
  在 `windows-boundaries` 補上 Windows 離線 Python 工具與上游補丁一致性驗證（`test_upstream_patch`、`test_disc_tools`、
  `test_pnach`、`test_explore_capture`、`test_ps2autotests`、`test_build_test_gate`、`test_new_port`），並新增
  獨立 `windows-iop` 工作建置與執行全部 9 套獨立 `ps2xIOP` CTest（零外部下載）。同時於 `ps2xIOP/CMakeLists.txt`
  （補丁 #23）為 MSVC 加上 `PUBLIC /utf-8`，確保獨立 IOP 建置在各種 Windows 字碼頁皆能正確通過 Unicode 檔名測試。


## 32. 第 4A–4C 階段審查修正（2026-12-08）

審查第 4A–4C 階段的程式碼及其合併後，發現以下問題。vendored 的修改收在上游補丁 #24（`patches/PS2Recomp_review_fixes_20261208.diff`）。

- **IOP 執行緒發出的 IOP→EE RPC**：
  - 舊問題：排入佇列的呼叫等 250 ms 逾時後仍留在佇列，EE 之後照樣執行；IOP 端重試時伺服器會跑兩次。
  - 修正：每個呼叫有狀態（排隊、執行中、完成、放棄）。逾時時，尚未開始的呼叫被撤回、永不執行；執行中的跑完，但回覆被丟棄。
  - 伺服器以例外離開（exec 或排程器轉移）時，只有它自己的呼叫失敗，排在後面的呼叫放回佇列前端並重新喚醒；以前整批都會遺失。
  - 測試：`IOP->EE RPC posted from the IOP thread ...`（以 `IopThreadScopeForTests` 把測試執行緒標成 IOP 執行緒）。
- **exec 重設與 IOP 喚醒**：`EeScheduler::resetForExec` 會清掉所有排隊事件，包含執行緒化 IOP 為已送出工作所發的喚醒事件。IOP 要等下一次 drain 之後才會再發，所以第一次 `LoadExecPS2` 之後 IOP→EE 指令就停了。現在 exec 重設後會重新排入喚醒事件。
- **exec 後的舊程式狀態**：舊程式的 SIF 指令處理器與緩衝區、SIF 封包槽（由重設時丟棄的 guest 呼叫持有）以及 EE RPC 伺服器／客戶端紀錄都會清除，IOP→EE 呼叫或指令不會再打到新程式已覆蓋的 RAM 位址。SIF 暫存器保留，因為 EE exec 不會重開 IOP。
- **`LoadExecPS2`／`ExecPS2` 程式碼檢查**：
  - 舊問題：執行期只能跑預先重編譯的程式碼，但 `LoadExecPS2` 會載入任何合法 ELF，然後在上面執行開機 ELF 的函式。
  - 修正：現在先在暫存區模擬載入，符合以下任一條件才接受：
    - 已註冊 overlay 映像與暫存內容在入口處相符；
    - 是開機 ELF 本身（檔案 CRC32 相同）；
    - CRC32 已用 `PS2Runtime::trustExecElfCrc32` 或 `PS2_EXEC_TRUSTED_CRC32` 宣告，且函式表在入口有函式。
  - 都不符合時，在 EE RAM 變動前拒絕，訊息會列出這些做法。
  - `ExecPS2` 遇到入口沒有函式時直接拒絕，不會先把舊程式重設掉。
  - 測試：`exec refuses code that was not recompiled ...`。
- **`CDVDFSV` 讀取錯誤**：以前讀取失敗會回傳填零的磁區並當作成功。現在交付可讀的前段磁區，在第一個失敗磁區停止，並由 `sceCdGetError` 回報 `SCECdErREAD`（`0x30`），沒有光碟時回報 `SCECdErNODISC`（`0x12`），直到下一個 N 指令。
- **ROMVER 區碼**：韓版序號（`SLKA`／`SCKA`）原本對應 `'K'`，但 PCSX2 `BiosTools.cpp` 不認得這個字母，會當成區碼 0（日本）。現在與 `SLAJ`／`SCAJ` 一樣對應亞洲區 `'H'`。
- **來源標註**：`ps2_romdir.cpp` 與 `cdvdfsv.cpp` 補上來源（exoteric33/ps2-native-recomp `f6d3068`，MIT），與 `THIRD_PARTY.md` 一致。
- **工具**：
  - `explore_capture.py merge-misses --format toml` 原本輸出整數，但 `ps2_recomp` 的 `entry_points` 只讀字串，現改為 `"0xADDR"`。
  - 新增 `apply-misses`：把主 ELF 的遺漏位址寫進 `recomp.toml`，可接重建指令。
  - `run` 的結束碼有意義了（另有 `--fail-on-misses`）；以前一律回傳 0。
  - `run_ps2autotests.py` 新增 `--prepare-cmd`：靜態重編譯器無法用同一個預建 runner 執行任意測試 ELF。
  - Windows 上 `--runner-cmd` 範本中加引號的執行檔路徑不再保留引號。
- **CI**：
  - 2026-12-07 的執行有兩處失敗：
    - `windows-boundaries`：Windows runner 的 `core.autocrlf=true` 讓 LF 補丁系列變成 "corrupt patch"，而且 `test_disc_tools` 需要 `chdunpack` 執行檔。
    - `headless`：同樣缺 `chdunpack` 執行檔。
  - 現在用 `.gitattributes` 讓 `patches/*.diff` 與 `third_party/src/PS2Recomp/**` 原樣檢出。
  - 原生 `chdunpack` 測試在未建置執行檔時跳過；會建置它的 `windows-boundaries` 設定 `PS2_REQUIRE_CHDUNPACK=1`，缺檔仍算失敗。
  - 原計畫的完整 `ps2x_tests` CI 工作一直沒加上，現在是手動觸發的 `.github/workflows/ps2x-tests.yml`（先 `fetch_deps.ps1`，再以相同測試閘門執行 `build_all.ps1`），不會在 push 時自動執行。

## 33. clang-cl 正式版路線：PGO 與 ThinLTO（2026-12-08）

以本基底製作的移植，發布時都用 clang-cl 與 lld-link 23.1.5 編譯 runtime，並用以該遊戲訓練的 profile 做 PGO；但基底本身只能用 MSVC 建置，也沒有訓練或檢查 profile 的方法。vendored 的修改收在上游補丁 #25（`patches/PS2Recomp_clang_pgo_20261208.diff`），教學見 [docs/PGO.zh-TW.md](docs/PGO.zh-TW.md)（[English](docs/PGO.md)）。

- **建置**：
  - `build_all.ps1` 現在預設用 clang-cl 建置 PS2Recomp（`-Toolchain clang`），搭配 Ninja 與各移植發布用的旗標（不設 `CMAKE_BUILD_TYPE`，`/O2 /DNDEBUG -msse4.1`）。
  - 找不到 LLVM 時會停下並說明取得方法，不會自動改用別的編譯器；`-Toolchain msvc` 保留 Visual Studio 建置。
  - 新參數：`-LlvmDir`、`-Pgo off|generate|use`、`-PgoProfile`、`-Lto off|runtime|all`。
  - 每種建置有自己的資料夾（`build\clang[-pgogen|-pgo][-lto-<模式>]\ps2recomp`，MSVC 是 `build\ps2recomp`）。
  - `kzvu.lib` 與 `pcsx2gs.dll` 仍用 MSVC。
- **CMake**（`cmake/PS2XClangRelease.cmake`）：
  - 加上 clang 編譯 runtime 的 SSE4.1 intrinsic 所需的 `-msse4.1`。
  - 從 clang 的資源目錄找 profile runtime。
  - 新選項 `PS2X_PGO`、`PS2X_PGO_PROFILE`、`PS2X_LTO`、`PS2X_LTO_JOBS`。
  - 使用 profile 時保留「profile 過期」與「未取樣」兩種警告，以便檢查建置記錄。
  - `ReleaseMode.cmake` 只在設定 `PS2X_ENABLE_FAST_MATH` 時才加 `/fp:fast`，對 clang-cl 不加 `/Qspectre-`。
- **profile 一定要寫到磁碟**：runtime、手把程式與兩個附帶的 runner 都用 `std::_Exit` 結束，會跳過 profile 寫出。`ps2x::pgoFlush()`（`ps2_pgo.h`）先寫出 profile，在非儀器化建置中什麼都不做。`PS2_EXIT_AFTER_SECONDS`／`PS2_EXIT_AFTER_FIELDS` 在主機秒數或客體場數到達後正常結束，讓訓練執行自行停止。
- **換了 profile 就會生效**：Ninja 不追蹤 profile 檔的內容。`build_all.ps1` 傳入以 SHA-256 命名的副本，所以新 profile 會讓全部重編，同一份 profile 再建置則什麼都不重編。
- **工具**：
  - `tools/fetch_llvm.py`：下載鎖定版本的 LLVM 23.1.5 Windows 套件，核對大小與 SHA-256，只把建置需要的部分解壓到 `third_party\_llvm\`。
  - `tools/pgo/pgo_train.py`，共四個指令：
    - `run`：依 TOML 或 JSON 檔中的工作量訓練，隱藏視窗、清乾淨環境、有逾時，並寫出收據。
    - `merge`：依權重合併 profile。
    - `report`：列出最熱的函式。
    - `check`：計算 `-Pgo use` 建置記錄中不相符的函式數。
  - `tools/perf/ab_cpu.py`：兩個版本同時跑在不重疊的兩半核心上，每對交換，回報各執行緒 CPU 與遊戲幀/秒。
  - `tools/perf/cpu_cap.py`：現在會回讀 Job Object 的限制。
  - 範本放在 `examples/pgo/`。
- **CI**：手動觸發的 `ps2x-tests.yml` 分 `msvc`、`clang`、`clang-pgo` 三個工作；`clang-pgo` 以 `ps2x_tests` 當工作量跑完整流程。`neutral-base.yml` 在 Windows 上執行 `tests.test_pgo_train`。
- **測試**：新增 2 項 `ps2x_tests`（非儀器化建置中的 `pgoFlush`、exit-after 設定），以及 `tests/test_pgo_train.py`。`tools/new_port.py` 優先找 clang 建置的工具。
- **這裡沒做的**：本庫沒有訓練任何遊戲。PGO.zh-TW.md §1 的數字來自各移植，各自在自己的場景與電腦上量測。

## 34. 光碟搜尋結果、不阻塞 IOP 的 IOP→EE RPC，以及 exec 的後續修正（2026-12-08）

2026-12-08 這一輪剩下的 Windows 修正。vendored 的修改收在上游補丁 #26（`patches/PS2Recomp_p5_fixes_20261208.diff`）。

- **`sceCdSearchFile` 的結果**：EE 端 stub、IOP `cdvdman` import 與 `CDVDFSV` 模組，三處填 `sceCdlFILE` 的方式都不同。stub 與 import 寫的是搜尋用的名稱（轉大寫、去掉 `;1`），沒有日期；`CDVDFSV` 只寫磁區與大小。現在光碟映像上的檔案三處都用 `packCdlFile`（`ps2_disc_image.h`），和 ps2sdk 的 `CD_cachefile` 填法相同：
  - `name` 是光碟上記錄的 ISO 9660 識別名，含 `;1`，大小寫不變。**行為改變**：原本拿搜尋字串（不含 `;1`）比對名稱的遊戲，現在看到的是光碟上的寫法，和 PS2 實機一樣。
  - `date[1..7]` 依序是目錄記錄的秒、分、時、日、月、年（little-endian，1900 + 記錄的年份）。`date[0]` 照舊：目錄是 2，檔案是 0。
  - `CDVDFSV` 會把整個結構寫進回覆，也寫進請求指定的 EE 位址（偏移 `0x124`）。

  從主機資料夾提供的檔案沒有目錄記錄，名稱維持舊寫法，也沒有日期。
- **不阻塞 IOP 的 IOP→EE RPC**：在執行緒化 IOP 下，IOP 執行緒呼叫 EE 伺服器的 `sceSifCallRpc` 會佔著 IOP 等 EE 執行緒，最多 250 ms：期間其他 IOP 執行緒、中斷、計時器都不會跑；需要 IOP 的 EE 伺服器只能等逾時才結束這次等待。`IopHost` 新增 `beginEeRpcCall`、`pollEeRpcCall`、`forgetEeRpcCall`；`PS2IopHostAdapter` 把呼叫放進同一個佇列後立刻返回。NOWAIT 的呼叫者繼續執行；等待模式的呼叫者像實機一樣睡到回覆抵達，IOP 照常運作。IOP 排程器會輪詢進行中的呼叫：寫入回覆、喚醒呼叫者、執行結束函式；回覆抵達也會結束 IOP 的閒置區段。這條路沒有逾時：EE 執行了它、exec 之後判它失敗、或執行緒化 IOP 停止時才結束。IOP 重設時會交還仍在進行的呼叫（尚未開始的不會再執行）。沒有覆寫新函式的 host、沒有執行緒化 IOP 的 host，以及在任何 IOP 執行緒之外（模組進入點）發出的等待模式呼叫，仍走會阻塞的 `callEeRpcServer`。
- **跨 exec 的已投遞 IOP→EE 呼叫**：`ExecPS2`／`LoadExecPS2` 之前投遞的呼叫指向舊程式的伺服器。`EeScheduler` 會計算 exec 次數（`execGeneration()`，atomic）；每個投遞的呼叫記下當時的次數，排空時判舊程式的呼叫失敗，不執行它。
- **`ExecPS2` 偵測不到的情況**已寫進文件（[GAME_PORTING.md](docs/GAME_PORTING.md) §6 與程式註解）：載入位址和開機 ELF 重疊、又沒有 overlay 映像的程式，會執行開機 ELF 的函式。這種程式要重新編成 overlay 映像。
- **工具**：`tools/perf/ab_cpu.py --no-exit-after a|b` 可以量測早於 `PS2_EXIT_AFTER_*` 的建置（通常就是移植目前發布的那一版）：過了 `exit_after_seconds` 從外部停掉它；CPU 取樣窗口完整、且有印 `[fps]` 行，這次執行就算數。之前這種基準永遠被判為無效。
- **文件**：[SYNC_TO_PORT.zh-TW.md](docs/SYNC_TO_PORT.zh-TW.md) §2.3 說明怎麼用帶上下文的 diff（`git diff -U3`、`git apply --reject`）把基底的單一改動帶進移植；`patches/` 裡的零上下文補丁只適用於鎖定的上游版本，套在移植的樹上會把區塊放錯位置。[PGO.zh-TW.md](docs/PGO.zh-TW.md) §3.2 指引較舊基底的移植去看那一節。
- **測試**：`IOP sceSifCallRpc to a threaded EE host does not block the IOP`（NOWAIT、等待中的執行緒、重設）；已投遞 RPC 測試加上跨 `resetForExec` 的過期呼叫，以及輪詢、forget、關閉投遞三種情況；三個光碟搜尋測試檢查識別名與日期；`PS2_EXEC_TRUSTED_CRC32` 解析；`ab_cpu.py` 參數檢查。

## 35. Sanitizer 測試在 Windows 上用 clang-cl 執行（2026-12-08）

14 個以 AddressSanitizer、UBSan 編譯 C++ fixture 的 Python 測試原本只支援 `g++`。所以在主要維護的 Windows 上它們一律跳過，只在 Linux 的 `headless` job 執行。現在改經 `tests/cxx.py` 編譯：Linux 照舊用 `g++`，指令不變；Windows 用 `clang-cl`，`-fsanitize` 檢查相同。vendored 原始碼沒有改動，因此沒有新的上游補丁。

- **`tests/cxx.py`**：依序從 `PS2X_LLVM_DIR`、`tools/fetch_llvm.py` 的資料夾、PATH、LLVM 預設安裝位置找編譯器（`PS2X_TEST_CXX` 可指定），並翻譯 `g++` 指令。它還負責三件事：
  - 依 sanitizer 執行庫選對應的 C 執行庫；
  - 以完整路徑連結 LLVM 的執行庫，避免連到 Visual Studio 自帶資料夾裡的舊版副本；
  - 把 ASan DLL 複製到執行檔旁。

  Windows 上的差異列在 [tests/README.md](tests/README.md)：沒有 UBSan `vptr`、沒有 LeakSanitizer、沒有 POSIX 堆疊上限的測試。
- **CTest 與 CI**：`tests/CMakeLists.txt` 找到 clang-cl 時，把每個測試登記為 `sanitizers-<suite>`；找不到編譯器時判為失敗，而不是跳過。`windows-boundaries` 會下載 LLVM 23.1.5（有快取）並執行它們，所以會擋下合併的 job 現在也涵蓋這些測試。Linux 的 `headless` job 照舊用 `g++` 執行，但不會讓整個 run 失敗。
- **實際執行後找到的 fixture 問題**（用 `g++` 時同樣存在）：
  - IPU runner fixture 跟不上目前的 generic runner：stub runtime 缺 `setMissesFile`，fixture 也沒連結 `ps2x::pgoFlush`。現在改為編譯正式的 `ps2_pgo.cpp`。
  - 複製進 fixture 的 UTF-8 原始碼，現在一律以 UTF-8 讀寫。
  - input fixture 補齊 `ps2_pad.cpp` 呼叫到的東西：Windows 上連結 `user32`，所有平台都連結 `ps2_pgo.cpp`。
  - `test_pnach`、`test_new_port`、`test_pgo_train` 拿暫存目錄和工具印出的路徑比對之前，先把暫存目錄 resolve。GitHub 的 Windows runner 上 `TEMP` 是 8.3 短路徑。這是本次修改第一次跑 CI 時發現的。
  - MiniTest 閘門改以 UTF-8 解讀驗證程式的報告。

## 36. 從鬼武者 3 移植回收的小型通用機制（2026-12-08）

把鬼武者 3 移植尚未提交的工作樹逐檔和本基底比對。它的差異大多其實本基底已經有了，有些還是更新的版本：主機 CPU 檢查、GS 等待節拍（`PS2_GS_WAIT_PACING`）、非同步 GS 下 1 ms 的主機輪詢、紋理回讀失敗保護、著色器編譯計時、補零的 MPEG 解析輸入、輸出重取樣，以及 GS 開不起來時退回 CPU 光柵。其餘部分中，遊戲內選單另外處理，遊戲本身的內容留在移植，通用的部分就是下表。每一項預設都是關閉或行為不變。補丁增量：`patches/PS2Recomp_port_harvest_20261208.diff`（第 27 號補丁）。

| 位置 | 內容 | 預設／理由 |
|---|---|---|
| `ps2xRuntime` `dod_gamepad.h/.cpp` | `dodGamepadDescribe`（列出每個已連接的手把：名稱、按鍵佈局家族 PlayStation／Xbox／任天堂、驅動哪個連接埠）、`dodGamepadSwap`（1 號和 2 號連接埠互換手把，先停震動）、`dodGamepadRumbleEnabled`。以裝置索引呼叫 SDL 時持有 `SDL_LockJoysticks` | 目前沒有呼叫端，遊戲內選單才會用到。這四個 SDL 函式以選用方式載入：舊版 `SDL2.dll` 照樣能驅動手把，只是清單是空的。SDL 判斷不出類型的手把（通用 X-input 手把）算作 Xbox 佈局，因為 SDL 把它們對應到 A/B/X/Y |
| `ps2xRuntime` `ipu/ps2_ipu.c` | `PS2_IPU_SEGMENT_HASH=1`（保留 `DOD_IPU_SEGMENT_HASH=1`）：每次 IPU 重設時，針對上次重設以來遊戲收到的輸出，印一行 `ipu-seg <序號> bytes=<位元組數> hash=<FNV-1a>`。`ps2_ipu_init` 會把序號歸零 | 純診斷，預設關閉。影片解碼在重設時重新開始，所以即使影片之前與時間有關的部分送出的量不同，兩個解碼器版本仍能逐段比對。新測試 `test_ipu_segment_hash`，這是第一個直接驅動 `ps2_ipu.c` 的測試（一個 CSC 巨集區塊） |
| `ps2xRuntime` `cmake/ps2x_required_hooks.py`、`CMakeLists.txt` | `PS2X_REQUIRED_HOOKS=<manifest.json>`：每次建置 `ps2EntryRunner` 前，清單裡的檔案必須符合記錄的 SHA-256。`record` 寫入清單；有檔案被改動或不見時建置停止，並指出是哪個檔案 | 預設為空，不檢查。給會手動修改生成碼或 vendored 檔案的移植：重新生成時若丟掉了手改，建置會失敗，而不是少了它照樣出貨。清單內容屬於各移植。新測試 `test_required_hooks` |
| `ps2xRuntime` `ps2_host_os.cpp` | 當機處理器保留它之前安裝的 `std::terminate` 處理器，寫完 minidump 後呼叫它 | 以前 `installCrashHandler` 會把它換掉，所以 `dod_runner` 自己的處理器（會印出例外訊息）從來不會執行。最後仍是 `abort()`。新 CTest 案例 `host-terminate-chain` |

`tests/cxx.py` 也接受 `-x c`（`/TC`），測試可以把 `ps2_ipu.c` 這類 C 原始碼當 C 編譯。

比對過但沒有收的：
- 一個有上限的延遲追蹤標頭：移植的樹裡沒有任何地方呼叫它，而且它的狀態快照讀的是遊戲的 RAM 位址。
- Direct3D 11 開不起來時跳出訊息框：本基底在那個時間點已經會退回 CPU 光柵。
- 針對一個熱點客體函式的原生函式接管，附帶影子重播比對模式：接管本身就是 `PS2Runtime::replaceFunction` 加上該函式自己的實作，比對模式則取決於那個函式的恢復點。上面的建置期檢查才是每個移植都用得到的部分。
- 強制內聯 `Ps2IsSpecialAddress`：本基底刻意不內聯（MSVC 下最大的生成函式堆疊框會加倍）；用 clang-cl 加 PGO 時由 profile 決定。量測之前不改（`frame_sizes.py`、`ab_cpu.py`）。

## 37. 給任何移植用的遊戲內選單（2026-12-08）

DoD、超人力霸王和鬼武者 3 的移植各自帶著一個由 PCSX2 GS 繪製的遊戲內選單。三者的程式碼大部分相同，差別在文字、配色和各移植要保存的設定。這次把共用的部分收進基底：一個與遊戲無關的選單服務、GS 選單表擴充到第 7 版，以及手把讀取中 Escape 和 START 的交接。在 runner 呼叫 `ps2_host_menu::enable` 之前選單都是關閉的；通用 runner 用 `host_menu = 1` 開啟。補丁增量：`patches/PS2Recomp_host_menu_20261208.diff`（第 28 號補丁）。GS DLL 那一半在 `third_party/src/pcsx2gs`，不在補丁系列的範圍內。

| 位置 | 內容 | 預設／理由 |
|---|---|---|
| `ps2xRuntime` `ps2_host_menu.h/.cpp`（新增） | 長按 Escape 0.75 秒，或 1P 手把的 START 1 秒，左側滑出一條選單欄，旁邊是頁面。頁面：顯示（視窗／無邊框，移植支援時還有獨佔全螢幕、視窗大小、本次執行的內部解析度）、聲音與手把（主音量、震動、`dodGamepadDescribe` 列出的已連接手把、1P／2P 裝置、用 `dodGamepadSwap` 互換前兩個手把、按鍵圖示）、診斷（效能列、本機資訊、`ps2_host_report` 的診斷包），以及需要確認的離開。移植提供了對應的 hook（`Hooks`）才會顯示那一列。改過的設定交給 `Hooks::save` | 關閉：`enable()` 之前 `hostTick` 立即返回，手把讀取看不到擁有者。選單開著時遊戲照樣執行。文字是英文；`Hooks::text` 負責翻譯，`Hooks::title`／`subtitle`／`theme` 給移植自己的外觀。CPU 光柵沒有 UI 層，所以選單在那裡保持關閉 |
| `pcsx2gs` `compat/HostStubs.cpp`、兩份 `pcsx2gs_api.h` | 選單表 `Pcsx2GsUi` 新增第 4 版 `button_wide`；第 5 版側欄組（`push_theme`／`pop_theme`、`dim`、`begin_sidebar`、`rail_cap`、`rail_item`、`rail_bottom`、`page_title`、`section`、`segment`、`PCSX2GS_PANEL_CENTER`、`PCSX2GS_THEME_*` 色槽）；第 6 版 `slider_int`／`slider_float`（限制範圍、不能輸入文字）；第 7 版 `overlay_text`／`overlay_mark`（畫在畫面上、不接受輸入、不會超出畫面的文字） | 欄位只往後加，F2／F3 面板繼續使用第 1–3 版。runtime 用到較新的欄位前會先檢查 `version`：遇到舊版 DLL，選單每頁改畫一個置中面板（第 3 版的 `begin_panel`，再舊就用 `begin_window`）。預設配色是中性的深色組 |
| `ps2xRuntime` `ps2_pad.cpp` | 選單佔用 Escape 或 1P 的 START 時，短按放開後仍會送給遊戲一次（Escape 送它綁定的按鍵，START 送 START）。選單開著時，以及關閉後直到選單裡用過的鍵和按鈕都放開之前，遊戲讀到的是放開的手把；手把按鈕改為操作選單。`DOD_PAD_SCRIPT` 新增 `PADSTART`：1P 手把的 START，走和實體手把相同的路徑 | 選單關閉時行為不變。新的輸入讀取案例 `menu-escape`、`menu-start`、`menu-open`、`padstart-owned`、`padstart-free` 兩邊都檢查 |
| `ps2xRuntime` `gs/dod_pcsx2_gs.h/.cpp` | `dodpcsx2::setScale`：新的內部解析度，由 GS 執行緒在下一次 vsync 套用 | 只有選單會呼叫 |
| `ps2xRuntime` `ps2_runtime.cpp`、`CMakeLists.txt` | 主機迴圈裡在 `ps2_host_report::hostTick()` 之前執行 `ps2_host_menu::hostTick()` | 選單關閉時立即返回 |
| `examples/generic_runner/main.cpp` | `host_menu = 1` 開啟選單，設定檔是 `game.ini`。`saveIniValue` 把改過的設定寫回：有該鍵的行就地改寫（註解、UTF-8 BOM、換行字元和行的順序都不變），沒有就在最後加一行；先寫暫存檔再改名。`perf_overlay = 0／1` 設定啟動時是否顯示效能列 | 兩者預設都不設定。`perf_overlay` 沒設定時，`PS2_PERF_OVERLAY=1` 照舊能開啟效能列 |

選單表版本：DoD 和超人力霸王的移植定義了第 4 版（`button_wide`）和第 5 版（側欄組）。本基底沿用這個編號，再加上第 6 版（滑桿）和第 7 版（畫面文字）。鬼武者 3 的移植對同樣的函式用了另一套編號：第 4 版是滑桿、第 5 版 `overlay_text`、第 6 版 `overlay_mark`、第 7 版 `button_wide` 和側欄組。runtime 只看表的版本、不看名稱，所以 `pcsx2gs.dll` 和 runtime 必須出自同一棵樹。移植改用本基底時兩者都要重新建置：鬼武者 3 的 DLL 配本基底的 runtime（或反過來）會呼叫到錯的函式。

留在各移植的：它們的文字、配色、設定檔，以及只有單一遊戲才有的列。這些透過 `Hooks` 交給選單。[docs/PORT_CASE_ONIMUSHA3.zh-TW.md](docs/PORT_CASE_ONIMUSHA3.zh-TW.md) 列出留在鬼武者 3 移植裡的修正，供參考。

測試：
- `test_host_menu.py`（新增；ASan／UBSan，CTest `sanitizers-host_menu`）：把正式的 `ps2_host_menu.cpp` 和記錄用的 raylib、GS、報告服務、手把、F2／F3 面板替身，以及各版本的假選單表編在一起。10 個案例：`enable()` 之前關閉；CPU 光柵下關閉；Escape 短按送給遊戲、長按開啟選單；START 短按、暫扣與關閉；側欄頁面與翻譯；舊版表改用置中面板；F2／F3 面板佔用選單槽；`PS2_HOST_MENU_TEST` 的腳本動作；隱藏視窗維持顯示模式；只有移植支援時才提供獨佔全螢幕。
- `test_neutral_base.py`：上面的五個輸入讀取案例。
- `test_ipu_init.py`：通用 runner 沒有 `host_menu` 時（沒有選單，效能列交給 `PS2_PERF_OVERLAY`）和有它時（交給選單的 hook，以及 `game.ini` 逐位元組改寫：BOM、註解、CRLF、重複的鍵、新加的鍵）。
