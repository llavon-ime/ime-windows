# 拉風輸入法 Windows 前端（TSF DLL）

本模組實作拉風輸入法的 Windows Text Services Framework（TSF）前端 DLL（`llavon-ime.dll`）。此 DLL 以同程序（in-process）方式載入至各宿主應用程式，並透過獨立的 Windows Named Pipe 與背景服務通訊。

---

## 執行期邊界與架構

```mermaid
flowchart LR
    HOST["宿主應用程式（x64 / x86 / AppContainer）<br/>載入 llavon-ime.dll"]
    SVC["llavon-ime-service.exe（x64）<br/>推論核心 ＋ 候選字 XAML Island"]
    DBG["llavon-ime-debugger.exe"]

    HOST -- "\\.\pipe\llavon-ime<br/>（預測與輸入模式）" --> SVC
    HOST -- "\\.\pipe\llavon-ime-candidate-ui<br/>（候選字顯示快照）" --> SVC
    HOST -- "\\.\pipe\llavon-ime-debugger<br/>（非同步診斷記錄）" --> DBG
```

- **前端 DLL 本地職責**：處理 TSF 組字狀態、候選字狀態管理、鍵盤路由與 `ITfCandidateListUIElementBehavior`。
- **背景服務遠端職責**：候選字視窗的 HWND 與 WinUI 3 XAML Island 皆由 `llavon-ime-service.exe` 擁有；前端只負責傳送可直接繪製的候選字快照。
- **跨架構共用**：x64 與 x86 前端共用同一份字表與單一 x64 背景服務，使用相同的 CLSID 與 Profile GUID，安裝時分別透過 64 位元與 32 位元 `regsvr32` 註冊至 `bin/llavon-ime.dll` 與 `bin/x86/llavon-ime.dll`。

---

## 建置與輸出

### 完整建置（含 x64 與 x86 前端）

從儲存庫根目錄執行：

```powershell
cmake --preset windows
cmake --build --preset windows
```

開發版產物位置：

- **x64 前端**：`build/windows/bin/llavon-ime.dll`（編譯於 `build/windows/frontend-x64` 後複製至此）
- **x86 前端**：`build/windows/frontend-x86/bin/llavon-ime.dll`

完整建置與 MSI 皆會打包雙架構前端；背景服務、候選字視窗與偵錯工具維持 x64。

### 獨立開發或驗證 x86 前端

若只需修改或測試 x86 前端，可使用專用 preset 略過模型、GPU 與 WinUI 相依項目：

```powershell
cmake --preset windows-x86
cmake --build --preset windows-x86
ctest --preset windows-x86
```

> [!NOTE]
> 完整建置預設使用 Visual Studio Generator；若既有的 x64 建置指定了非預設的 Visual Studio 版本，獨立 configure `windows-x86` 時須傳入相同的 `-G`。

---

## 關鍵相容性與連結約束

### 1. 強制靜態連結 C++ Runtime（`/MT`）與 JSON 相依項目

x64 與 x86 前端皆於獨立子建置中分別以 `x64-windows-static` 與 `x86-windows-static` triplet 編譯，靜態連結 C++ Runtime 與 `yyjson`（reflectcpp 的 JSON 後端）；主建置的 `service` 等元件則維持 `x64-windows`。

> [!CAUTION]
> **切勿將前端改回動態連結 `/MD` 或引入私有執行階段 DLL。**
>
> 1. **避免宿主舊版 Runtime 衝突**：TSF 會將 DLL 載入任意第三方程式，部分宿主會在自身目錄附帶較舊的 `msvcp140.dll`（例如 Dropbox 附帶 14.29）；動態連結時 DLL 會綁定至該舊版，導致 `std::mutex` 等處直接崩潰。
> 2. **滿足 AppContainer 載入規則**：SearchHost 等 AppContainer 宿主僅會從自身套件相依項目與系統目錄解析 DLL，**不會搜尋輸入法安裝目錄**。一旦缺少任何相依 DLL，TSF 就會完全無法啟用。

### 2. 字表與服務路徑解析

- **字表（`bopomofo_char.json`）**：兩種架構皆從共用的 `bin/../tables` 載入（x86 DLL 會先離開 `bin/x86`）；使用儲存庫 preset 建置的開發版另可直接讀取 `ime-core/table`。
- **背景服務**：開發版 x86 DLL 預設尋找 `build/windows/bin/llavon-ime-service.exe`，亦可透過環境變數 `LLAVON_IME_SERVICE_PATH` 指定後端路徑。

### 3. Qt 應用程式組字顯示相容性

Qt 的 IMM 輸入路徑會將 `TARGET_NOTCONVERTED` 顯示屬性解讀為反白選取範圍，套用至整段組字時容易出現「整段黑底」的顯示異常。

- **偵測機制**：即時檢查目前宿主程序是否已載入 Qt Windows 平台外掛 `qwindows.dll` 或 `qwindowsd.dll`（涵蓋常見 Qt 5／6 的 Release 與 Debug 組態），**不依賴程式名稱**。
- **處理方式**：偵測到時跳過套用 `GUID_PROP_ATTRIBUTE`，並清除組字範圍繼承的顯示屬性，改由 Qt 宿主的原生 preedit 樣式呈現。此例外不影響整句預測、候選字與游標操作；非 Qt 宿主維持原本的顯示屬性。
- **安全與邊界**：僅讀取目前程序的已載入模組清單，不載入額外外掛、不注入其他程序，且**不快取結果**（以涵蓋輸入法啟用後才載入外掛的情境）。靜態連結或重新命名平台外掛的 Qt 組態無法透過此機制辨識。

---

## 工作列與輸入模式圖示

| 圖示類型 | 配色與行為規則 |
| --- | --- |
| **中／英模式按鈕**（`input_mode_zh*.ico`、`input_mode_en*.ico`） | 唯讀查詢 `HKCU\Software\Microsoft\Windows\CurrentVersion\Themes\Personalize\SystemUsesLightTheme` 並監聽其變更（取得焦點時亦會重檢；讀取失敗視為深色主題）。使用者可在設定的「工作列圖示顏色」固定為黑色或白色，以相容第三方工作列改色工具。 |
| **服務不可用狀態**（`input_mode_unavailable*.ico`） | 無法連線至背景服務時改顯示 `X`，避免誤判為英文模式。背景服務不可用且工作佇列空閒時，前端每 **500 ms** 自動重試查詢輸入模式，服務恢復後即自動還原「中／英」圖示，無須按 Shift 或重新切換焦點。 |
| **品牌圖示** | 沿用 `service/src/assets/llavon_tray.ico` 的白底圖示以同時適應深淺色工作列（Windows 僅對微軟內建輸入法依主題重繪品牌圖示，第三方輸入法圖示會原樣呈現）。 |

> [!NOTE]
> - Windows 11 工作列不支援依 `TF_LBI_STYLE_TEXTCOLORICON` 自動為圖示配色，因此不使用該旗標。
> - `src/assets/input_mode_*_white.ico` 與 `src/assets/input_mode_*.ico` 為同一套字形，修改任一組時請務必同步更新另一組。

---

## 診斷與端對端延遲量測

`TextService` 直接持有來自共用非同步函式庫 `llavon::debug-client` 的 `llavon::debug::Logger`，每個 TSF 宿主程序皆以獨立記錄產生端連線至 `\\.\pipe\llavon-ime-debugger`。

- **計時起點（`start`）**：若宿主提供對應的 test 回呼則從 `OnTestKeyDown` 起算，否則從 `OnKeyDown` 起算。
- **輸出時機**：僅在 `ITfTextEditSink::OnEndEdit` 確認由預測觸發的讀寫 edit session 完成時，才輸出 `frontend_e2e_ms`。
- **耗時拆解**：同一筆記錄會將 `frontend_e2e_ms` 細分為：
  1. 輸入模式檢查與 `ready`
  2. 前文擷取
  3. 預測往返（IPC + 推論）
  4. Edit session 等待與套用（`edit_apply_ms`，再細分為編輯準備、`SetText`、顯示屬性與選取範圍）
  5. 編輯通知
- **校驗不變量**：分段加總誤差 `partition_error_ms` 必須維持趨近於零。

---

## 測試與驗證

本機可針對 x64／x86 執行 DLL／COM 載入、組字、字表路徑與 Pipe 測試，以及由 x64 Pipe Server 啟動 x86 AppContainer Client 的跨架構整合測試（此測試組目前不在 CI 執行）：

| 測試目標 | 執行指令範例 | 驗證內容 |
| --- | --- | --- |
| **AppContainer 級 DLL 載入測試** | `ctest --preset windows -R frontend-dll-load`（需先建置 `frontend-dll-load-tests`） | 檢查在僅有系統相依項目的環境下能否成功載入 DLL，並直接透過 COM Factory 建立實例 |
| **字表路徑解析測試** | `ctest --preset windows -R frontend-mapping` | 將測試程式與真實字表部署至 x64／x86 安裝與開發目錄布局，清除字表環境變數並切換至無關工作目錄，輸入完整注音驗證漢字候選正常產出 |
| **x86 完整前端測試** | `ctest --preset windows-x86` | 執行 x86 前端的組字、按鍵路由、候選導覽、字表與 Pipe 安全測試 |

> [!IMPORTANT]
> 自動化測試不會向系統註冊輸入法；完整的 TSF 啟用、AppContainer 宿主（如 SearchHost）實機打字，以及安裝／解除安裝流程，仍須於安裝後進行互動式驗證。
