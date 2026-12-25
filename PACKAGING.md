# 打包與發布指南

本文件說明拉風輸入法（Windows）的建置產物、安裝程式行為、CI 發布流程、自動更新機制與執行期路徑解析。一般開發與本機建置可直接參考 [快速開始](#快速開始)。

## 產物總覽

所有建置產物皆輸出至 `build/windows/`：

| 產物 | CMake Target / Preset | 說明 |
| --- | --- | --- |
| 程式本體 | `llavon-ime-artifacts`（preset `windows`） | 輸出至 `build/windows/bin/`，供本機開發與測試 |
| `llavon-ime-1.0.0-windows.msi` | `llavon-ime-msi`（preset `package`） | 獨立 MSI 安裝檔，**不含模型**，適合系統管理或大量部署 |
| `llavon-ime-1.0.0-setup.exe` | `llavon-ime-setup` | Web Installer，內含 MSI 與模型下載輔助程式；一般使用者發行版本 |

> [!TIP]
> `llavon-ime-setup` 會自動相依並先建置 MSI，因此要產生正式發布用的安裝檔，直接建置 `llavon-ime-setup` 即可。

---

## 快速開始

### 建置環境需求

- **Visual Studio 2022 Build Tools**（安裝「使用 C++ 的桌面開發」工作負載）
- **CMake 3.31** 以上
- **.NET 8 SDK**（`dotnet` 須在 `PATH` 中；WiX 會在建置時自動從 NuGet 還原至建置目錄，無須全域安裝）

### 常用指令

```powershell
# 1. 初次設定：初始化 vcpkg 並執行 configure
./vcpkg/bootstrap-vcpkg.bat -disableMetrics
cmake --preset windows -DLLAVON_IME_WIX_ACCEPT_EULA=ON

# 2. 只建置程式本體（不含安裝檔）
cmake --build --preset windows --parallel

# 3. 建置獨立 MSI
cmake --build --preset package --parallel

# 4. 建置 Web Installer（會一併建置 MSI）
cmake --build build/windows --config Release --target llavon-ime-setup --parallel
```

若僅修改背景服務、設定視窗或候選字視窗（皆編譯於背景服務內），可只重建服務目標以縮短等待時間：

```powershell
cmake --build build/windows --config Release --target llavon-ime-service --parallel
```

> [!WARNING]
> - `package` preset 只會重建 MSI，**不會**更新 `build/windows/` 中既有的 `setup.exe`。
> - 若 `llavon-ime-setup` 建置中途失敗，舊版 `setup.exe` 會留在原地；測試安裝前請先確認檔案修改時間。

---

## 建置選項

| CMake 選項 | 預設值 | 說明 |
| --- | --- | --- |
| `LLAVON_IME_WIX_ACCEPT_EULA` | `OFF` | 打包必填。WiX 7 要求建置者接受其 [EULA 與維護費條款](https://docs.firegiant.com/wix/osmf/)；設為 `ON` 後會自動執行 `wix eula accept wix7`（CI 預設開啟）。 |
| `LLAVON_IME_ENABLE_CUDA` | `OFF` | 額外編譯 CUDA 推論後端。需安裝 CUDA Toolkit，且 vcpkg 須能找到 `nvcc`。 |
| `LLAVON_IME_MODEL_SHA256` / `LLAVON_IME_MODEL_SIZE` | 空字串 | `setup.exe` 校驗預設 GGUF 模型所用的雜湊與大小。CI 會傳入固定值；本機留空時會自動從 Hugging Face 解析。 |

預設建置透過 `vcpkg.json` 的 `llama-vulkan` feature 同時啟用 **CPU** 與 **Vulkan** 後端，使用者可在設定中自由切換推論裝置。CPU 後端會將各指令集變體編成可動態載入的模組，於執行期自動挑選最快且相容的版本，因此 AVX2 與 AVX-512 電腦共用同一份安裝檔。

---

## 安裝程式行為

### 1. MSI（`llavon-ime-1.0.0-windows.msi`）

- **全系統安裝（x64）**：部署 `bin/`、`tables/`、`licenses/` 至安裝目錄。
- **雙架構 TSF 註冊**：分別以 64 位元與 32 位元 `regsvr32` 註冊 `bin/llavon-ime.dll` 與 `bin/x86/llavon-ime.dll`；解除安裝時同步取消兩種架構的註冊。
- **系統整合**：
  - 新增背景服務的開機自動啟動項目。
  - 建立開始功能表的解除安裝捷徑（同時掛載 Windows Toast 通知所需的 `AppUserModelID`）。
- **授權彙整**：收錄本專案、`ime-core`、vcpkg 第三方套件授權，以及模型權重的 CC BY-NC 4.0 授權條款。
- **升級與檔案占用處理**：
  - 安裝前會先通知並停止既有背景服務。
  - 設定 `MSIRESTARTMANAGERCONTROL=DisableShutdown`：僅偵測檔案占用而**不強制關閉**載入輸入法 DLL 的應用程式；被占用的檔案會排程於重新開機後替換。
  - 解除安裝時會清理安裝目錄內殘留檔案與空目錄。

### 2. Web Installer（`llavon-ime-1.0.0-setup.exe`）

以 WiX Burn Bundle 封裝上述 MSI 與輕量級模型下載輔助程式，執行流程如下：

1. 下載建置時指定的 GGUF 模型，並驗證檔案大小與 SHA-256。
2. 將驗證通過的模型存放至 `%ProgramData%\Llavon IME\models\<revision>`；若本機已有相符且完整的檔案則直接略過下載。
3. 執行內嵌 MSI 完成主程式安裝。

由於模型存放於安裝目錄之外，升級或重新安裝 MSI 不會刪除既有模型。

### 3. LoRA Trainer（不隨安裝程式打包）

安裝程式不包含 LoRA Trainer。CMake 僅在編譯期內嵌 `lora-trainer` 子模組的固定 commit：

- 開啟訓練視窗時，背景服務僅讀取對應 `commit-<SHA>` Release 的 manifest 檢查版本。
- 使用者明確點擊安裝後，才下載並驗證 CPU 版壓縮檔（`win-x64-cpu`）。
- 若需 NVIDIA GPU 加速訓練，可另行安裝 CUDA 加速元件（由訓練器直接從 NuGet 下載）。Windows 版不提供 ROCm 支援。

---

## 發布與自動更新

### 版本號規則

- **GitHub Release 與 Manifest**：由 CI 以台北時區（`Asia/Taipei`）產生 CalVer：`YYYY.MM.DD.<1000 + GITHUB_RUN_NUMBER>`，對應 Release tag `v<CalVer>`。
- **MSI 與 `setup.exe` 內部版本**：固定為 `1.0.0`，讓本機建置與正式版本可互相覆蓋升級，改版時無須重新 configure。

### 發布通道

| 通道 | 觸發方式 | 浮動 Tag | Manifest |
| --- | --- | --- | --- |
| **滾動發布（Rolling）** | Push 至預設分支時由 CI 自動建置並發布 | `latest`（標記為 Pre-release） | `latest.json` |
| **穩定版（Stable）** | 手動執行 **Promote Stable** workflow | `stable`（標記為 Latest） | `stable.json` |

```mermaid
flowchart LR
    PUSH["Push 至預設分支"] --> CI["CI 建置<br/>setup.exe + MSI"]
    CI --> LATEST["滾動發布 (latest)<br/>更新 latest.json"]
    LATEST -- "手動執行 Promote Stable<br/>(沿用原檔與 Build 號，不重建)" --> STABLE["穩定版 (stable)<br/>更新 stable.json"]
```

- **原檔升級**：升級為穩定版時**不會重新建置**，而是直接沿用既有滾動版的 `setup.exe`、MSI、build 號與 commit。因此兩通道的 build 號可直接比較新舊，使用滾動版的使用者不會因穩定版發布而被誤判為有更新。
- **操作方式**：至 GitHub Actions 選擇 **Promote Stable** → **Run workflow**，於 `version` 填入欲升級的版本號（例如 `2026.11.02.1250`）；留空則直接升級目前的滾動版。
- **防護限制**：不允許將穩定版降級回比目前更舊的 build；在首次升級前，設定頁的穩定版區塊會顯示「尚未發布」。

### 應用程式內更新流程

1. 開啟設定視窗時，背景服務同時讀取 `stable.json` 與 `latest.json`（記錄各通道最新版 `setup.exe` 的 URL、大小與 SHA-256），分別顯示兩個通道的更新狀態。
2. 使用者點擊任一通道的更新按鈕後，檔案下載至 `%LocalAppData%` 並嚴格驗證大小與 SHA-256；驗證不符即中止。
3. 透過 `runas` 以 `-quiet -norestart` 參數啟動 `setup.exe`（Windows 會跳出 UAC 提示，但背景靜默安裝、不顯示精靈介面）。

> [!NOTE]
> 更新資訊透過 HTTPS 自 GitHub Release 取得，manifest 本身未另外加上獨立簽章。

### 重大更新通知

重大更新僅適用於 **穩定版**。執行 **Promote Stable** 時於 `major_update` 欄位填入單行摘要（上限 200 字元），CI 會將其寫入 `stable.json` 與 Release 說明：

- 後續若執行未填寫 `major_update` 的穩定版升級，系統會保留最近一次的重大更新資訊，確保較晚檢查更新的舊版仍能收到提醒；已安裝該版或更新版本的使用者則不會收到。
- 背景服務於啟動後約 **10 分鐘**會在背景檢查一次。若穩定版存在尚未安裝的重大更新，且使用者已開啟「更新通知」（預設開啟），即顯示 Windows Toast 通知（不會自動下載或安裝）。

> [!NOTE]
> Windows Toast 通知仰賴安裝程式建立的開始功能表捷徑，直接執行建置目錄下的 `llavon-ime-service.exe` 不會彈出通知。此外，目前未註冊通知中心所需的 COM 啟用程式，因此通知消失後不一定會保留於通知中心內。

---

## 安裝目錄結構與路徑解析

### 安裝後的目錄結構

```text
<install-root>/
├── bin/
│   ├── llavon-ime.dll              # x64 TSF 前端 DLL
│   ├── x86/
│   │   └── llavon-ime.dll          # x86 TSF 前端 DLL
│   ├── llavon-ime-service.exe      # 背景服務（含設定與候選字視窗）
│   ├── llavon-ime-debugger.exe     # 多程序診斷與偵錯工具
│   └── （Windows App SDK 執行階段 DLL 與資源）
├── tables/
│   ├── bopomofo_char.json
│   └── tokenizer-v2.json
└── licenses/
```

Windows App SDK 以自含（Self-contained）方式部署於 `bin/` 內，使用者無須額外安裝 Windows App Runtime。

### 路徑解析順序

所有執行檔皆不依賴目前工作目錄，開發版與安裝版共用同一套解析規則。

#### 背景服務（模型與字表）

依序採用第一個有效來源：

1. **命令列參數**：`llavon-ime-service.exe <model-path> <tables-dir>`
2. **環境變數**：`LLAVON_IME_MODEL_PATH`、`LLAVON_IME_TABLES_DIR`
3. **標準安裝位置**：`%ProgramData%\Llavon IME\models\current.revision` 指向的已驗證模型；字表為 `bin/../tables`
4. **舊版相容位置**：`bin/../models`

> [!IMPORTANT]
> **舊詞表模型自動回退**：若已儲存的模型設定或命令列指定了舊詞表模型，服務會在 Vulkan 預熱前將其拒絕，並改載入已安裝的新版預設模型。替換成功後會自動清除儲存的模型覆寫，避免下次啟動重複選回舊模型（相容的自訂模型則會保留）。若連預設模型亦載入失敗，服務會彈出包含模型路徑與錯誤原因的對話框，並在等待使用者點擊「確定」期間持有單一實例鎖，防止前端重試時重複彈窗。

#### 前端 DLL（`bopomofo_char.json` 字表）

1. 環境變數 `LLAVON_IME_TABLES_DIR`
2. 共用目錄 `bin/../tables`（x86 前端會先從 `bin/x86` 返回共用 `bin`）
3. 開發版預設位置（使用儲存庫 preset 時）：原始碼目錄的 `ime-core/table`

#### 跨架構通訊與自動啟動

x64 與 x86 前端共用同一份字表與單一 x64 背景服務：

- **預測與輸入模式 Pipe**：`\\.\pipe\llavon-ime`。連線失敗時，前端會自動啟動背景服務（優先使用 `LLAVON_IME_SERVICE_PATH`，否則搜尋共用 `bin/llavon-ime-service.exe`）後重試。
- **候選字 UI Pipe**：`\\.\pipe\llavon-ime-candidate-ui`。

詳細的 Pipe 權限與容錯機制請參閱 [ipc/README.md](ipc/README.md)。

---

## 疑難排解

### Configure 時找不到 Windows App SDK 的匯入函式庫

舊的 `build/windows` 快取可能未正確指定目標平台。請強制重新設定一次：

```powershell
cmake --fresh --preset windows -DLLAVON_IME_WIX_ACCEPT_EULA=ON
```

### vcpkg 每次建置都整批重新編譯

專案 preset 已啟用 `--x-abi-tools-use-exact-versions`，以固定版本工具避免 CI runner 升級改變 ABI hash。若仍發生非預期的整批重編：

1. 下載 CI 產出的 `llavon-ime-vcpkg-abi` artifact。
2. 比對前後兩次的 `vcpkg_abi_info.txt`，確認是哪個輸入項變動（例如 `powershell`、`cmake`、`triplet_abi` 等）。
3. 針對實際變因修正，**切勿直接修改 cache key 掩蓋問題**。

### 更新後輸入法仍停留在舊版

安裝時若仍有應用程式載入舊版 TSF DLL，MSI 會排程於重新開機後替換檔案。請重新啟動 Windows 以完整套用新版。

---

## 附錄：WinUI 3 建置技術說明

- 設定視窗、系統匣選單與候選字視窗皆採用 **Windows App SDK（WinUI 3）XAML Islands**。
- XAML 原始檔位於 `service/src/settings/ui/` 與 `service/src/candidate/ui/`，透過 `service/src/ui_resources.rc` 以 RCDATA 資源內嵌至 `llavon-ime-service.exe`。
- `cmake/WinUI3.cmake` 整合了 Microsoft 實驗性的 Windows App SDK CMake 支援，所有套件版本與雜湊皆鎖定於 `cmake/winui3.packages.lock.json`，建置全程無須 Visual Studio `.sln` 方案檔。
- 產生 C++/WinRT 投影時需引用 WebView2 中繼資料，但程式執行期**完全不使用亦不部署** WebView2。
