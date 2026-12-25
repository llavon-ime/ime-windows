# 共用後端的 Windows Named Pipe 安全與容錯設計

本文件說明拉風輸入法在單一 Windows 登入工作階段內跨帳號、跨架構（x64／x86）及跨沙盒（AppContainer／Low IL）共享背景服務的 Named Pipe 權限模型、連線復原機制與驗證方式。

---

## 共用架構設計

- **單一登入工作階段共用一份後端**：同一個 Windows 登入工作階段只啟動一個推論服務實例，由不同本機帳號透過相同的 session pipe 共用既有後端，不依 User SID 重複載入多份語言模型。
- **保留既有名稱與鎖定機制**：沿用 session pipe 名稱與 `Local\LlavonImeServiceInstance` 單一實例 Mutex。不同桌面工作階段仍維持各自獨立一份服務。

### 實作參考與授權

本模組的安全描述符與容錯模式參考以下開源實作，完整授權聲明隨專案收錄於 `ipc/` 目錄並安裝至 `licenses/`：

| 專案 | 授權 | 採用設計與本專案調整 |
| --- | --- | --- |
| [azooKey-Windows](https://github.com/fkunn1326/azooKey-Windows/blob/master/crates/server/src/lib.rs) (`AZOOKEY-LICENSE.txt`) | MIT | 放行本機 Users（`BU`）、Administrators（`BA`）、SYSTEM（`SY`）、AppContainer（`AC`）、Restricted Code（`RC`）並設定 Low Integrity Label；本專案額外保留 LPAC 授權 |
| [Microsoft PowerToys](https://github.com/microsoft/PowerToys/blob/main/src/common/interop/two_way_pipe_message_ipc.cpp) (`POWERTOYS-LICENSE.txt`) | MIT | Client 請求明確資料／屬性權限；Server 首次宣告名稱後，在交接已接受連線前先建立替補 Listener，確保 Pipe 名稱永不中斷 |
| [Google Mozc](https://github.com/google/mozc/blob/master/src/base/win32/win_sandbox.cc) (`MOZC-LICENSE.txt`) | BSD 3-Clause | 明確 Owner／Group、OW ACE、Mutex 同步與 Client SQOS；本專案將跨帳號存取擴充至 `BU` |

---

## 存取權限與安全模型

### 物件權限表

| 核心物件 | Owner / SYSTEM (`SY`) / Administrators (`BA`) | Users (`BU`) / AppContainer (`AC`) / LPAC / Restricted (`RC`) | Integrity Label (SACL) |
| --- | --- | --- | --- |
| **Named Pipe** | `GA`（完全控制） | `GRGW`（保留舊版 `GENERIC_READ`／`GENERIC_WRITE` Client 相容性） | `S:(ML;;NW;;;LW)`（允許 Low IL 寫入，拒絕 Untrusted IL） |
| **啟動／單一實例 Mutex** | `GA`（完全控制） | `GX`（開啟 Handle 僅請求 `SYNCHRONIZE`） | `S:(ML;;NW;;;LW)`（避免其他帳號遇 `ACCESS_DENIED` 而誤判無既有後端） |

### 關鍵設計說明

1. **為什麼 Server ACL 仍保留 `GRGW`**：
   新版前端 Client 已改用明確的資料與屬性權限開啟 Pipe（不請求 `FILE_CREATE_PIPE_INSTANCE`）。然而升級後，SearchHost 等既有 TSF 宿主程序在重開機前仍可能載入舊版 DLL（請求 `GENERIC_READ`／`GENERIC_WRITE`）。若 Server 僅授予新版所需的最小權限，舊版 AppContainer Client 會收到 `ERROR_ACCESS_DENIED`。
   - Windows 的 `FILE_GENERIC_WRITE` 包含與 `FILE_CREATE_PIPE_INSTANCE` 同位元的 `FILE_APPEND_DATA`，因此此相容性授權同時隱含建立 instance 的權限。
   - 一般 Client **絕不會**取得 `WRITE_DAC` 或 `WRITE_OWNER`。
2. **跨帳號與未提權管理員**：
   - `BU` 為跨帳號一般使用者的允許 ACE；即使未提權管理員 Token 上的 `BA` 為 deny-only，仍可透過啟用的 `BU` 正常連線。
   - `RC` 與 Package ACE 滿足受限 Token 與 AppContainer 的額外檢查；未具備任何符合 SID 的 Token 一律拒絕。
3. **Mutex 原子性**：
   首次建立單一實例 Mutex 時使用 `CREATE_MUTEX_INITIAL_OWNER` 原子取得所有權，並完整保留 `ERROR_ALREADY_EXISTS` 作為單一實例判斷依據。
4. **Client 連線策略**：
   Client 直接開啟 session pipe，不額外查詢 Server 程序或比對執行檔路徑，也不要求宿主帳號與 Pipe Owner 相同；連線時透過 SQOS 限制 Impersonation 層級並明確拒絕遠端 Client。

> [!IMPORTANT]
> **安全邊界聲明**
> - 權限設定**僅套用於本程式建立的 Pipe 與 Mutex**，絕不修改任何執行檔 ACL、Registry、Windows 帳號、UAC 或系統安全政策。
> - 放行 `BU` 是刻意的跨帳號共用取捨：同一工作階段內具備權限的本機帳號皆可向同一後端傳送協定指令，但請求處理與訓練資料仍由執行後端的帳號負責儲存。

---

## Listener 復原機制（防止後端存活卻失聯）

為避免單一連線異常或瞬斷導致背景服務存活卻永久無法接受新連線，Server 實作以下防護：

- **獨占首次建立**：首次建立 Pipe 強制加上 `FILE_FLAG_FIRST_PIPE_INSTANCE`。若系統中已存在其他 Server，保留錯誤並重試，絕不靜默附掛至陌生實例。
- **無縫交接（Replacement-First）**：接受 Client 連線後，**先建立下一個替補 Pipe Instance**，再將已連線的 Handle 交給 Client Handler，確保 Client 立即斷線也不會釋放 Pipe 名稱。
- **非同步重試**：建立或交接失敗時保留 Listener，透過非同步計時器每 **250 ms** 重試一次，不退出監聽迴圈，也不重新載入模型。
- **完整 Overlapped I/O 狀態處理**：涵蓋 `ConnectNamedPipe` 同步成功、`ERROR_PIPE_CONNECTED` 與 `ERROR_IO_PENDING` 三種路徑，並於等待完成後核對實際 I/O 結果；取消或 Context 銷毀時，必先取消並回收所有 pending I/O，再釋放 `OVERLAPPED` 與 Event。
- **錯誤隔離**：個別 Client 處理失敗不影響後續 Listener；預測與候選字 Listener 內的例外皆記錄並重試。
- **前端連線診斷**：前端在 `CreateFileW` 失敗時，會透過 `OutputDebugStringW` 記錄錯誤碼、PID、存取權限、旗標與目標 Pipe 名稱。

> [!WARNING]
> 上述機制無法克服持續性的系統資源耗盡、其他程序長期搶占名稱、更嚴格的自訂沙盒或系統安全政策（相關錯誤將持續記錄並重試）。更新程式後，須重新啟動背景服務與既有宿主程序，新的 ACL、存取權限與連線邏輯才會全面生效。

---

## 驗證與測試

| 測試目標 | 涵蓋範圍 |
| --- | --- |
| `pipe-security` | Authz 模型驗證跨帳號 `BU`、未提權／已提權管理員、`SY`、`AC`/`LPAC`/`RC`、舊版 generic 讀寫權限，以及拒絕 Client 修改 ACL；Win32 實測 Low IL 預測／單向候選 Pipe 讀寫、共用 Mutex 與單一實例競爭 |
| `service-pipe-listener` | 直接測試背景服務的 async accept helper：連續注入 4 次建立失敗，並確認立即斷線的 Client 不會阻斷後續 5 次請求／回應 |
| `pipe-appcontainer` | 以 `NtCreateLowBoxToken` 與 `CreateProcessAsUserW` 啟動真實 AppContainer 子程序（父子端皆確認 `TokenIsAppContainer`），交叉測試舊／新 Server ACL × 舊／新 Client 的四種組合，涵蓋雙向 overlapped、單向同步與單向 overlapped 讀寫（新版直接呼叫前端的 `connect_service_pipe`），並驗證移除 Package Grant 後即使允許 Everyone／Low IL 仍會被真實 AppContainer 拒絕 |
| `logger-transport` / `frontend-dll-load` | 驗證既有記錄傳輸通道與前端 DLL 載入行為 |

> [!NOTE]
> 所有測試皆僅使用以測試程序 PID 命名的暫存物件、降權 Token 與測試自身的子程序；**不建立系統帳號或 AppContainer Profile、不寫入 Registry、不安裝輸入法**。Authz 模擬不等於實際跨帳號登入，測試用 AppContainer 子程序亦不等於 SearchHost 本體；實際 UAC 與特定應用程式行為仍須現場實測驗證。

---

## 參考文件

- [Named Pipe Security and Access Rights](https://learn.microsoft.com/en-us/windows/win32/ipc/named-pipe-security-and-access-rights)
- [Mandatory Integrity Control](https://learn.microsoft.com/en-us/windows/win32/secauthz/mandatory-integrity-control)
- [SID Attributes in an Access Token](https://learn.microsoft.com/en-us/windows/win32/secauthz/sid-attributes-in-an-access-token)
- [Restricted Tokens](https://learn.microsoft.com/en-us/windows/win32/secauthz/restricted-tokens)
- [NtCreateLowBoxToken](https://learn.microsoft.com/en-us/windows/win32/secauthz/ntcreatelowboxtoken)
