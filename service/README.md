# 拉風輸入法 Windows 背景服務

本模組實作拉風輸入法的常駐背景服務（`llavon-ime-service.exe`），負責承載 Named Pipe 伺服器、本機推論核心（透過 `ime-core` 子模組）、系統匣圖示、WinUI 3 設定與候選字視窗、GPU Boost 電源管理、加密訓練資料蒐集，以及本機 LoRA 微調流程。

---

## 系統架構與執行緒模型

```mermaid
flowchart LR
    TSF["TSF 前端 DLL<br/>(x64 / x86)"]
    PIPE_P["推論工作執行緒<br/>\\.\pipe\llavon-ime"]
    UI_STA["WinUI 3 共用 STA (ui::UiThread)<br/>系統匣 / 設定視窗 / 候選字視窗"]
    WRITER["低優先權寫入執行緒<br/>SQLite WAL + 加密"]
    DBG["llavon-ime-debugger.exe<br/>\\.\pipe\llavon-ime-debugger"]
    GPUW["隱藏子程序<br/>--amd-gpu-boost-worker"]
    LORA["llavon-lora.exe<br/>（按需啟動）"]

    TSF -- "預測 / 輸入模式" --> PIPE_P
    TSF -- "\\.\pipe\llavon-ime-candidate-ui" --> UI_STA
    PIPE_P -- "10s 暫存送出" --> WRITER
    PIPE_P -- "未命名 Event + 共用記憶體" --> GPUW
    UI_STA -- "背景工作執行緒" --> LORA
    PIPE_P -- "ime-core::Logger" --> DBG
    UI_STA -- "LogInformation::debug" --> DBG
```

### 程序與 UI 生命週期

設定視窗、候選字視窗與共用的 WinUI 3 Runtime 皆編譯於單一執行檔 `llavon-ime-service.exe` 中，所有介面皆不在宿主應用程式的 TSF 執行緒內運作：

- **`ui::UiThread`**：擁有程序唯一的 WinUI `Application`、STA 執行緒與 Dispatcher。由於 WinUI 關閉後無法於同程序重新初始化，此物件貫穿服務整個生命週期。
- **視窗 RAII 與預建策略**：`candidate::CandidateUi` 與 `settings::SettingsUi` 以 RAII 管理各自視窗，且**必須於 `ui::UiThread` 之前解構**。服務在開始接受 IPC 請求前即預先建立兩個視窗並保持隱藏，讓首次顯示候選字無須等待 UI 初始化；若 UI 初始化失敗代表安裝或環境異常，服務將直接結束而非殘缺運行。
- **執行緒隔離**：
  - 推論工作執行緒負責 `\\.\pipe\llavon-ime` 與 `ime-core` 推論，**絕不執行 XAML、密碼衍生、加密或訓練資料庫 I/O**。
  - 候選字顯示快照經由獨立的 `\\.\pipe\llavon-ime-candidate-ui` 傳送（不與預測 Pipe 共用連線或協定），收到後僅排入共用 STA 更新。
  - `SettingsConfiguration` 提供設定視窗初始值；`SettingsActions` 封裝設定視窗對服務的呼叫（於呼叫端執行緒同步執行，耗時工作由設定視窗自行排入背景執行緒）。
- **例外安全邊界**：每個 `SettingsActions` 操作皆須自行攔截所有例外，並以回傳值（`false`、`std::nullopt`）回報失敗；由於 UI 與推論同程序，任何未攔截例外若傳入 XAML 事件處理器將導致整個服務終止。

---

## 原始碼結構與系統介面

### 目錄職責

原始碼依執行階段職責（而非作業系統名稱）劃分：

| 目錄／檔案 | 職責 |
| --- | --- |
| `src/service/` | 常駐服務核心：預測／候選 IPC、系統匣圖示、GPU Boost、訓練資料讀寫、LoRA 訓練管理與背景任務 |
| `src/service/debug/` | `ime-core::Logger` 與獨立安裝之 `llavon::debug-client` 間的輕量轉接層 |
| `src/ui/` | 共用 WinUI 3 STA Runtime、啟用器、Dispatcher、XAML Metadata 與資源載入輔助工具 |
| `src/settings/` | 設定視窗與系統匣選單（各自擁有 HWND 與 `DesktopWindowXamlSource` XAML Island），XAML 位於 `src/settings/ui/` |
| `src/candidate/` | 候選字視窗（單一 HWND 與 XAML Island），XAML 位於 `src/candidate/ui/` |
| `src/ui_resources.rc` | 以 RCDATA 內嵌設定與候選字 XAML 資源 |

### 執行檔、Named Pipe 與環境變數總覽

| 類別 | 名稱／路徑 | 說明 |
| --- | --- | --- |
| 服務執行檔 | `llavon-ime-service.exe` | 常駐背景服務（主執行緒持有系統匣） |
| 偵錯工具 | `llavon-ime-debugger.exe` | 獨立多程序記錄檢視器（由系統匣選單按需啟動） |
| 預測 Pipe | `\\.\pipe\llavon-ime` | 預測請求與輸入模式切換 |
| 候選字 UI Pipe | `\\.\pipe\llavon-ime-candidate-ui` | 候選字顯示快照專用單向通道 |
| 偵錯工具 Pipe | `\\.\pipe\llavon-ime-debugger` | 記錄輸出（候選字 UI 追蹤以 `LogInformation::debug` 呈現於 **Debug messages** 頁） |
| 使用者設定檔 | `%LOCALAPPDATA%\Llavon IME\settings.json` | 儲存模型路徑、推論裝置與功能開關 |
| 訓練資料庫 | `%LOCALAPPDATA%\Llavon IME\training-data\commits.sqlite3` | 加密保存的訓練資料 SQLite（可用 `LLAVON_IME_TRAINING_DATABASE_PATH` 覆寫） |
| Vulkan 快取 | `%LOCALAPPDATA%\Llavon IME\vulkan-cache` | 明確傳遞給 `ime-core` 的持久快取目錄 |
| 模型路徑覆寫 | `LLAVON_IME_MODEL_PATH` | 覆寫預設模型路徑（一般啟動仍以已儲存設定優先） |
| 字表目錄覆寫 | `LLAVON_IME_TABLES_DIR` | 覆寫字表搜尋目錄 |
| LoRA 開發覆寫 | `LLAVON_IME_LORA_ASSETS_DIR`、`LLAVON_IME_LORA_CLI_PATH` | 開發與測試時覆寫 LoRA 資產根目錄與訓練器執行檔路徑 |

---

## 設定、候選排序與自動更新

### 模型與推論設定

- 啟動時讀取 `%LOCALAPPDATA%\Llavon IME\settings.json` 並轉換為 `ime-core::CoreConfig`；在設定視窗變更模型或推論裝置時，**立即熱重載推論核心**。
- 模型載入完成後，設定視窗會接收 `ime-core` 回報的實際執行階段狀態（目前後端、硬體描述、裝置 ID 與 GPU offload 狀態），並與使用者設定檔中的「下次啟動／變更項目」分開保存。

### 候選字調整：「關閉 她 / 它 / 牠」

- **預設關閉**，設定保存於 `settings.json`，切換後自下一次預測立即生效。
- 開啟後會將「她」、「它」、「牠」以外排名最高的候選字移至清單第一位，其餘候選字維持原本相對順序；底層模型預測與機率分佈保持不變。

### 版本檢查與應用程式內更新

- 每次開啟設定視窗時，於設定工作執行緒上自動比對內嵌建置資訊與 GitHub Release 的 **`stable.json`（穩定版）** 與 **`latest.json`（滾動發布）** manifest。
  - CI 建置依建置編號排序比較；本機開發建置則顯示其 commit 是否與發布版本不同，不猜測新舊。
  - HTTP 請求設定 **2 秒逾時取消**，確保網路或 GitHub 回應緩慢時絕不阻塞 UI。
- 僅於使用者明確點擊 **更新** 後才下載安裝程式；驗證檔案大小與 SHA-256 通過後，以靜默模式並透過 UAC 提權啟動 WiX `setup.exe`。
- MSI 維持固定內部版號 `1.0.0`，使本機建置與正式版本可無縫互相覆蓋。安裝前會先釋放背景服務與 TSF 資源而保持其他應用程式運行；若仍有應用程式占用舊版 TSF DLL，Windows 將於重新開機後完成替換。詳細發布流程請見 [PACKAGING.md](../PACKAGING.md)。

---

## GPU Boost 與 Vulkan Pipeline 預熱

### 1. GPU Boost 租約機制

**GPU Boost** 預設開啟（可於設定關閉，選擇持久化）。當背景服務於支援的 NVIDIA 或 AMD 驅動上收到 `Ready`、`Prefill` 或 `Predict` 請求時，會啟用或續期 **2 秒租約**；逾時無請求即自動釋放。

- `Ready` 請求**僅處理 Boost 續期**，不會建立推論 session 或解碼任何 token。
- 關閉 GPU Boost 設定會停止續期既有租約，使其於原訂 2 秒期滿時自然失效。

#### NVIDIA 後端

透過 NVAPI 低延遲提示，作用於與推論 GPU PCI 位址相符的離屏（off-screen）D3D11 裝置。

#### AMD 後端（OpenCL 時脈模式擴充與容錯 Worker）

AMD 端動態從系統 OpenCL 驅動解析選用擴充 [`clSetDeviceClockModeAMD`](https://github.com/ROCm/clr/blob/develop/opencl/amdocl/cl_profile_amd.h)，租約期間請求 `Peak`，閒置、切換模型／裝置或關閉服務時還原為 `Default`：

- **精準裝置比對**：OpenCL 裝置必須同時吻合 AMD Vendor ID 與推論 GPU 的 PCI 位址。若推論後端僅回報 `VulkanN`（如 Radeon 860M），服務會解析名稱唯一的 Vulkan 實體裝置、取得其 Windows LUID，再查詢對應 DXGI adapter 的 PCI 位址；名稱重複、缺少 LUID 或身分不明確者一律拒絕，**絕不假設 Vulkan 與 DXGI 列舉索引對應**。
- **非侵入式設計**：屬裝置級驅動電源模式請求（受功耗與溫度牆約束，可能提高記憶體時脈、功耗、溫度與風扇轉速）。全程不建立 OpenCL context、queue、kernel 或保活負載，不設定手動頻率、不超頻、不寫入 Registry；推論仍執行於 Vulkan。
- **選用降級與重試**：缺少進入點、拓撲資訊或驅動不支援時僅停用 Boost，不影響推論。唯讀查詢成功即視為可用，僅在 `Peak` 成功時記錄 `AMD GPU boost applied`，收到 `Default` 確認時記錄 `AMD GPU boost restored`。暫時性啟用失敗最多每秒重試一次，且重試前會先送出 `Default`。
- **獨立隱藏 Worker 程序（防當機卡死 Peak）**：
  - 所有 AMD 驅動呼叫皆委派給隱藏的 `llavon-ime-service.exe --amd-gpu-boost-worker` 子程序執行（於 singleton、模型與 UI 初始化之前啟動）。
  - 父子間透過**未命名 Event 與共用記憶體**搭配明確繼承 handle 清單通訊，不公開任何命令 Pipe。
  - Worker 持續監看繼承的父程序 handle：即使父服務異常終止，存活的 Worker 仍會獨立重試還原 `Default`（最多 **30 次**）。
  - 每張裝置配備專屬 Mutex，避免前一個 Worker 尚未還原完畢時，新啟動的 Worker 就搶先請求 `Peak`。IPC 逾時會暫停後續 Boost 並通知 Worker 還原，限制推論執行緒等待驅動的最長時間。
- **限制與注意事項**：
  - 若驅動無回應、還原持續失敗，或包含 Worker 在內的整個程序樹皆被強制終止，則無法保證還原。
  - 此 API 還原為 `Default`（非還原先前其他工具設定的模式快照），請避免同時執行其他外部時脈控制軟體。
  - 驅動回傳的查詢欄位單位與更新頻率不一，不可解讀為即時時脈（MHz）或比例；在 `Default` 成功後查詢仍可能回傳看似 Peak 的數值，實際頻率須以獨立遙測工具（如 ADL）確認。

### 2. AMD 筆電 GPU Boost 驗證步驟與基準觀察

1. 於設定中選擇 AMD Vulkan 推論裝置，並確認執行階段回報已啟用 GPU offload（CPU 推論不會觸發 AMD 後端）。
2. 從系統匣結束既有服務後，於建置目錄 `bin/` 以 PowerShell 啟動以收集診斷：
   ```powershell
   ./llavon-ime-service.exe 2> amd-boost.log
   ```
   若記錄出現 `already running`，代表自動啟動搶先執行，請結束該實例重試；帶 `--amd-gpu-boost-worker` 的隱藏實例是時脈擁有者，並非重複的服務。
3. 以約 **250 ms** 間隔輸入數個字，暫停至少 5 秒後再繼續輸入，確認記錄依序出現 `AMD GPU boost applied` 與 `AMD GPU boost restored`（每個後端僅記錄一次）。
4. 比較 Boost 開啟與關閉時的表現（特別是閒置超過 2 秒後的首次預測、切換模型／裝置與正常結束），並以獨立工具監看 GPU 時脈與功耗。
5. **當機復原測試**：於 `Peak` 生效期間僅終止父服務程序，確認獨立存活的 Worker 成功還原 `Default`（注意：終止整棵程序樹會連同 Worker 一併結束）。
6. 若記錄顯示時脈模式 Worker 不可用，請記下 GPU 型號與驅動版本；推論仍應正常運作（支援 Vulkan 不代表支援 AMD 選用 OpenCL 擴充）。

> [!NOTE]
> **測試與實測發現**
> - 自動化測試 `amd-gpu-boost-worker-tests` 以模擬驅動覆蓋子程序 IPC 生命週期、父程序終止、延遲呼叫與還原失敗，**不會變動硬體時脈**。
> - 在 Radeon 860M（Windows 驅動 `32.0.22032.6002`）上，排除暖機後以 250 ms 實際閒置間隔（250.022–250.530 ms）各取 56 筆樣本：Boost 關閉中位數 **9.227 ms**（P95 **15.668 ms**），開啟中位數 **9.119 ms**（P95 **15.857 ms**），差異微小且不足以證明穩定改善。
> - 先前實測與線上服務曾在 3–15 ms 的請求間偶發 **473.767 ms / 603.283 ms / 764.094 ms** 的延遲突增，經插樁確認幾乎全數落在快取對齊的 `llama_decode()`，主因為 **Vulkan 矩陣 pipeline 延遲建立**（單靠時脈提示無法消除）。舊版 `Session::ready()` 僅於額外 context 解碼單一 token，未涵蓋實際小 batch 變體，因此 Windows 端 `Ready` 已不再呼叫 `Session::ready()`。

### 3. Vulkan Pipeline 預熱與磁碟快取

為徹底消除首次輸入與小 batch 變體觸發的 Vulkan 著色器編譯卡頓：

- **載入期一次性預熱**：`ime-core` 在載入模型時、開始處理請求前，主動預熱小 batch、較大矩陣 kernel 與已填入資料的 attention 快取，接著清除合成的 KV 狀態並保留已就緒的 context 供第一個工作階段直接使用。無相容快取時於 860M 約增加 4–5 秒啟動時間，不產生週期性 GPU 工作，也不改變實際推論 batch 大小（CUDA 與 CPU 初始化不變）。
- **明確注入快取路徑**：背景服務主動將 `%LOCALAPPDATA%\Llavon IME\vulkan-cache` 傳入 `ime-core`（跨平台 ggml Vulkan 後端不假設預設路徑，宿主未提供時維持停用）。
- **完整性與隔離**：快取鍵涵蓋 GPU、驅動版本、Vulkan Cache UUID 與後端結構版本，附帶 checksum 並採原子替換；遺失、損毀或不相容時自動重建，I/O 失敗不阻塞推論。模型準備完成即刻寫盤（無須等正常關機），且**預測路徑絕無快取寫入、絕不變更 Registry**。
- **診斷日誌**：啟動記錄中的 `[VK_CACHE] loaded`、`miss`、`saved` 分別代表命中、未命中與寫入。固定的 ggml fork 與細節請見 [ime-core/vcpkg-ports/README.md](../ime-core/vcpkg-ports/README.md)。

---

## 訓練資料收集與 JSON 匯出／匯入

### 1. 資料收集與 10 秒防誤打暫存視窗

每次完成注音組字送出時，前端會傳送原始前文、送出文字與原始注音讀音給背景服務，轉換為與公開驗證集結構一致的資料列寫入 SQLite `training_commits`（WAL 模式）：

- **欄位語義**：
  - `context`、`answer`、`padding_json`：結構對齊公開驗證集；混合送出中的字面字元與未完成輸入保留為 `literal` 或 `rawReading`。
  - `revice`：只要該次送出任一位置曾手動選字即為 `true`（原始注音讀音維持不變）。
  - `training_state`：僅允許 `pending`、`excluded` 或 `trained`。
  - `event_id`、`event_type`、`revision_of`：`revision_of` 為可空欄位，用於追溯修改歷史及預留未來修正偵測。
- **無效資料過濾**：完全不含注音讀音的送出直接捨棄；服務啟動時亦會清理既有仍為 `pending` 且純含字面字元的資料列。轉檔訓練時，字面字元可作為後續位置的前文，但每筆記錄須至少含一個完整可訓練的注音讀音（未完成的 `rawReading` 不可訓練）。
- **10 秒撤銷保護**：新送出先以明文僅暫存於服務記憶體中 **10 秒**。若前端回報同一 TSF context 針對最新送出立即按下 `Backspace`，即刻捨棄該筆暫存、永不寫入 SQLite；否則於逾時或同一收集工作階段收到下一筆送出時，交由低優先權寫入執行緒加密並寫入資料庫（修正偵測絕不解密既有紀錄）。
- **加密與安全規格**：所有加密細節與密碼管理見 [COMMIT_ENCRYPTION.md](COMMIT_ENCRYPTION.md)。此結構刻意不匯入舊版 JSONL 原型資料。

### 2. 提交記錄 JSON 匯出與匯入（後端 API）

`TrainingDataWriter` 提供同步方法（須於工作執行緒呼叫）：
- `export_training_data(password, event_ids)` / `export_training_data_to_file(password, destination)`
- `preview_training_data_import(json, password, tables_directory)`
- `import_training_data(json, password, tables_directory)`

> [!NOTE]
> 設定視窗的 **「開始改進模型」→「匯出訓練資料」** 已串接匯出功能（可選存檔路徑，於背景匯出所有已儲存記錄，含已訓練與已排除資料，不受篩選條件限制亦不需下載模型或訓練器；取消對話框不匯出）。**匯入功能目前僅提供後端 API，尚未開放 UI 或 IPC 入口。**

#### 匯出規則與格式（Format Version 1）

- 匯出內容為 **未加密 UTF-8 明文 JSON**；寫入檔案時先寫同目錄暫存檔再原子取代目標檔案，失敗時清理暫存檔。密碼僅用於本機驗證與解密，絕不出現在 JSON 中。
- 不指定 `event_ids` 時匯出所有仍有效的記錄（含 `excluded` 與已有訓練關聯者）；指定 `event_ids` 時，任一不存在、已退役或重複的 ID 皆導致整次匯出失敗。尚在 10 秒暫存視窗內的送出不屬於已儲存記錄，不會被提前確認或匯出。

```json
{
  "format_version": 1,
  "source_id": "保留匯出的來源識別",
  "export_id": "保留匯出的批次識別",
  "records": [
    {
      "event_id": "session:123",
      "version": "保留匯出的原始版本識別",
      "action": "keep",
      "content": {
        "context": "我們明天一起去",
        "answer": "公園",
        "padding": [
          {"syllable": "ㄍㄨㄥ", "tone": 1},
          {"syllable": "ㄩㄢ", "tone": 2}
        ],
        "revice": false
      }
    }
  ]
}
```

#### 匯入動作與內容驗證

| `action` | 行為與限制 |
| --- | --- |
| `keep` | 保持原資料不變；`content` 須與原始匯出完全一致（防止外部工具改寫卻未標記 `modify`） |
| `modify` | 以完整 `content` 更新（不可省略欄位）。通過驗證但內容未變者計入 `kept`，不重加密亦不建新版本 |
| `delete` | 明確刪除該筆；`content` 須與原始匯出完全一致 |
| *（未出現於 `records`）* | 完全不處理；空的 `records` 不會刪除任何資料 |

- **欄位與可訓練性檢查**：
  - `revice` 沿用資料庫欄位名，語義為「曾手動選字」（非版本號）。
  - `padding` 每項只能是 `syllable` + 整數 `tone`（1–5）、`literal` 或 `rawReading` 之一。
  - 原先不完整的記錄允許 `keep` 或 `delete`，但經過 `modify` 後必須完全可訓練：`answer` 的 Unicode scalar 數量須等於 `padding` 長度、`literal` 須逐字相符、每個完整注音須於目前字表具備對應答案的可用 token、至少一個完整注音且不可含 `rawReading`。顯示用 `reading` 由 `padding` 自動重建；模型 vocabulary size 與最大序列長度仍由後續資料集建立流程檢查。
- **解析器安全上限**：拒絕未知／重複欄位、重複 ID、缺少 `action`、型別錯誤、非法 UTF-8、嵌入 NUL、尾隨字元與不支援版本。單份 JSON 上限 **64 MiB / 100,000 筆**，單筆 `context`/`answer` 上限 **256 KiB**，單筆 `padding` 上限 **4,096 項**（超出時請以指定 ID 分批匯出）。

#### 完整性、原子性、重播保護與訓練歷史保留

- **來源與指紋驗證**：本機快照僅儲存識別與以解鎖金鑰計算的內容指紋（不另存明文，避免短句無鹽雜湊外洩）。匯入時核對來源、批次成員與原始版本；資料若自匯出後曾變動或 ID 不屬該批次，回報 issue 且整批不套用。缺失記錄不重建：`modify` 回報衝突，`keep`/`delete` 計入 `already_missing`。
- **預覽與原子交易**：`preview_*` 的 `applied` 恆為 `false`，`valid()` 代表無記錄層級 issue。正式匯入在單一寫入交易內重新檢查所有記錄，任一 issue 或 SQL 錯誤即全批回滾。結果的 `kept`/`modified`/`deleted` 為計畫筆數，須搭配 `applied` 判斷是否生效。格式、來源、密碼、字表載入或 I/O／SQL 錯誤會拋出例外，且所有診斷訊息絕不含對話明文。
- **重播識別與重設失效**：每筆成功的 `modify`/`delete` 皆記錄重播識別；重複匯入相同請求計入 `already_applied` 而不重複套用（若想對同一筆改做其他操作須重新匯出；同批次未處理記錄仍可分批匯入）。重設對話資料會清除快照並輪換來源識別，使所有舊匯出立即失效。
- **保護歷史訓練關聯**：無訓練關聯的記錄可直接原地修改或實體刪除；已有 `lora_run_commits` 關聯或舊版使用狀態不明者，會保留原始加密內容與歷史關聯——刪除時改為退役並排除後續訓練，修改時退役原記錄並建立 `pending` 新版本（`revision_of` 指回原記錄，結果的 `replacements` 提供新舊 `event_id` 對照），不影響已訓練模型。
- **訓練併發鎖（`TrainingDataLease`）**：訓練管理器自讀取記錄至完成／失敗／取消全程持有 `TrainingDataLease`（支援移交背景執行緒並以 RAII 釋放），期間禁止匯入套用、單筆刪除、排除或重設。直接整合後端的呼叫端亦應持有該 lease，搭配資料庫交易提供跨連線原子性。

---

## 本機 LoRA 個人化訓練

### 記錄狀態流轉與訓練選項

1. 開啟設定視窗的 LoRA 對話框時，列出所有 `pending` 記錄並預設全選。
2. 開始訓練時，未勾選的 `pending` 記錄改為 `excluded`；成功寫入資料集的記錄須待**訓練與 GGUF 匯出皆完成**後才更新為 `trained`（無法轉換者維持 `pending`）。
3. **樣本權重**：含手動選字（`revice == true`）的可訓練記錄貢獻 **3 個樣本**，其餘貢獻 **1 個樣本**；預設每個 epoch 重新洗牌（訓練歷史仍僅計算原始記錄數）。
4. **進階模式**：
   - **候選表 aware loss**：預設關閉（傳入 `--no-candidate-loss`，使用完整詞彙表 causal cross entropy）；開啟後改用候選表限制的 loss，設定會記錄於訓練歷史詳情。
   - **訓練到記住為止**：每 epoch 後重評所有手動選字目標並重複訓練，直到每個目標都在其候選集合中勝出；會拒絕相同因果前綴卻有衝突目標的資料，且不可搭配超低預設組合。
   - **只訓練錯誤項目**：每 epoch 後重評所有目標，下一個 epoch 僅針對驗證失敗者計算 loss；除非同時開啟「訓練到記住為止」，否則仍受 epoch 上限約束。

#### 預設訓練超參數

源自 `lora-trainer/docs/step-search-results.md`：

| 參數 | 預設值 | 參數 | 預設值 |
| --- | --- | --- | --- |
| Rank / Alpha | `8` / `16` | Target Modules | `q_proj,v_proj` |
| Dropout | `0` | Precision | `FP32` |
| Batch Size / Grad Accum | `1` / `1` | Warmup / Weight Decay | `0` / `0` |
| Epochs / Max Steps | `5` / `-1` | Max Grad Norm | `1` |
| Learning Rate | `1e-4` | Seed / Shuffle / Device | `42` / 開啟 / `auto` |

UI 透過輪詢背景服務顯示下載與訓練進度，支援隨時取消，完成後可透過既有熱重載回呼直接套用 `personalized-Q4_K_M.gguf`。所有資料轉換、隱藏子程序執行與檔案操作皆於背景工作執行緒進行。

### 基礎模型與訓練器資產管理

| 元件 | 來源與下載原則 | 本機存放位置與生命週期 |
| --- | --- | --- |
| **基礎模型** | 固定 `tony65535/llavon-ime-llama-250m`（CC BY-NC 4.0），僅在使用者點擊下載／更新後依 HF revision 取得 `config.json`、`ime_vocab.json`、`model.safetensors` | `%LOCALAPPDATA%\Llavon IME\training-assets\tony65535--llavon-ime-llama-250m\<revision>` |
| **訓練執行產物** | 本機訓練輸出 | `training-assets\runs\` 下依每次訓練獨立建目錄；保留 `adapter_model.safetensors`、`adapter_config.json`、`training_state.json` 供重匯出。新模型成功套用後僅保留最新量化 GGUF（失敗保留舊檔），中間產物 `f16` GGUF 匯出後立即刪除 |
| **LoRA Trainer（CPU）** | CMake 固定子模組 commit，對應 `commit-<SHA>` manifest；僅下載 `win-x64-cpu` ZIP（內含 CPU 版 LibTorch），驗證大小、SHA-256、壓縮路徑與安裝後 manifest | `%LocalAppData%\Llavon IME\tools\lora\<version>\win-x64-cpu`（以 `current.install` 記錄目前版本；備用舊路徑為 `%ProgramFiles%\Llavon IME\tools\lora\llavon-lora.exe`）。選定版本後自動清理其他版本（含舊版 `cuda`/`rocm` 目錄），清理不追蹤 reparse point 且不誤刪無關檔（清理失敗僅顯示警告） |
| **CUDA 加速元件（選用，約 3 GB）** | 執行 `llavon-lora runtime install --backend cuda --json` 由訓練器自 NuGet 下載並驗證 TorchSharp CUDA LibTorch，逐行回報 JSON 進度（取消後保留已完成套件可續傳）。Windows 版不提供 ROCm | `%LocalAppData%\Llavon IME\tools\torch-runtimes`（獨立於訓練器版本目錄，更新訓練器時可沿用）。透過 `llavon-lora runtime list --json` 查詢狀態，訓練時傳入 `--runtime-root`；未安裝卻選 `cuda` 會在開訓前提示 |

> [!NOTE]
> 模型檢查與下載使用 WinRT `Windows.Web.Http` 搭配 `co_await` 分塊讀取與進度回報，背景服務的專用工作執行緒僅在最外層邊界等待，取消時同步中止進行中的 HTTP 請求。

---

## 建置與 UI 測試

### XAML 資源與修改位置

- **候選字視窗**：`src/candidate/ui/candidate_page.xaml`（欄位與頁尾）、`candidate_item.xaml`（單列候選字）、`theme.xaml`（字型、欄寬、淺色／深色／高對比筆刷）。C++ 負責更新文字、選取、編號與分頁，並量測 XAML 樹取得目前 DPI 的原生尺寸。
- **設定視窗與系統匣選單**：`src/settings/ui/`。
- 兩者皆由 `src/ui_resources.rc` 以 RCDATA 內嵌，修改任一 XAML 後皆須重新建置 `llavon-ime-service`。

### 完整建置

```powershell
git submodule update --init --recursive
cmake --preset windows
cmake --build --preset windows
```

頂層專案將 `ime-core` 與本模組納入同一 CMake 建置圖與 vcpkg manifest；預設啟用 Vulkan，若需額外編譯 CUDA 後端請於 configure 時加入 `-DLLAVON_IME_ENABLE_CUDA=ON`。

### 互動式桌面 UI 整合測試

在互動式 Windows 桌面上，可啟用選用的候選字／設定整合測試（涵蓋雙向啟動順序、不搶焦點顯示、欄寬調整、螢幕邊緣定位、隱藏／顯示與 UI 用戶端重啟）：

```powershell
cmake --preset windows -DLLAVON_IME_ENABLE_UI_TESTS=ON
cmake --build build/windows --config Release --target candidate-ui-tests candidate-pipe-protocol-tests
ctest --test-dir build/windows -C Release -R 'candidate-(ui|pipe-protocol)' --output-on-failure
```
