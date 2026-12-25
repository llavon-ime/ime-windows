# 拉風輸入法 Windows 偵錯工具

本模組提供獨立的多程序記錄檢視器（`llavon-ime-debugger.exe`）與記錄產生端傳輸函式庫（`llavon::debug-client`）。偵錯工具擁有固定的 `\\.\pipe\llavon-ime-debugger` Named Pipe 伺服器，可同時接收背景服務與多個 TSF 前端宿主程序的診斷串流。

---

## 核心架構

```mermaid
flowchart LR
    SVC["llavon-ime-service.exe<br/>(ime-core::Logger 轉接)"]
    TSF["各 TSF 宿主程序<br/>(TextService Logger)"]
    LIB["llavon::debug-client<br/>（非同步工作執行緒＋延遲格式化）"]
    DBG["llavon-ime-debugger.exe<br/>\\.\pipe\llavon-ime-debugger"]

    SVC --> LIB
    TSF --> LIB
    LIB -- "Named Pipe" --> DBG
```

### `llavon::debug-client` 產生端函式庫

內部靜態函式庫 `llavon::debug-client` 提供非同步的 `llavon::debug::Logger`，設計目標為零阻塞、低負擔：

- **兩種 `log` 多載**：可直接傳入既有的 UTF-8 字串，或傳入延遲求值（lazy）的訊息工廠函式。
- **非同步執行**：字串格式化與 Named Pipe 寫入皆於專屬的 logger 工作執行緒執行。
- **零浪費短路**：當未連線至偵錯工具或訊息遭拒絕時，延遲訊息工廠函式**完全不會被呼叫**。

### 候選字 UI Logger 生命週期

候選字 UI runtime 擁有獨立的 logger 轉接器，並將 `ime-core::Logger` 注入其視窗：

- **安全停機順序**：先銷毀所有候選字視窗，再停止 logger 工作執行緒，最後才卸載候選字 UI 相關元件。
- **無懸空指標**：延後處理的記錄訊息只擷取數值（capture by value）而不持有視窗指標，並在工作執行緒上完成 UTF-8 格式化。

---

## 效能指標與分頁說明

偵錯工具介面宣告於 `src/debugger/ui/debugger_page.xaml`，以 `Pivot` 作為根分頁容器。未來新增偵錯頁面時，只需加入同層的 `PivotItem` 元素，無須在 C++ 中重建視窗版面。

### 主要延遲指標

| 指標 | 定位 | 定義 |
| --- | --- | --- |
| `frontend_e2e_ms` | **主要指標** | 涵蓋從 `OnTestKeyDown`（若宿主未提供則為 `OnKeyDown`）起算，至 `ITfTextEditSink::OnEndEdit` 確認由預測觸發的讀寫 edit session 完成為止的完整端對端耗時 |
| `predict_ms` | 次要指標 | 推論核心的單次模型預測耗時 |

### 內建偵錯分頁

| 分頁名稱 | 對應記錄類型 | 顯示內容與特性 |
| --- | --- | --- |
| **Diagnostics** | `LogInformation::general` | 連線狀態、`frontend_e2e_ms` 與 `predict_ms` 統計摘要，以及一般診斷記錄 |
| **Context** | `LogInformation::context` | 推論核心擷取的原始前文，以及依該次請求 token 進行 `tokenize → detokenize` 還原後的前文對照 |
| **Memory** | `LogInformation::memory` | 推論核心每次寫入短期記憶的文字內容；每次寫入獨立成段，並以分隔線區隔 |
| **Debug messages** | `LogInformation::debug` | 候選字視窗的生命週期、版面配置、繪製與錯誤追蹤。具備固定上限且與 **Diagnostics** 完全隔離，UI 追蹤訊息絕不會擠掉延遲記錄或干擾延遲樣本 |
