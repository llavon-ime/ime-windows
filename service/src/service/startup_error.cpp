#include "startup_error.hpp"

#include <windows.h>

#include <algorithm>

namespace llavon::service {

std::wstring startup_error_text(std::string_view reason, const std::filesystem::path& model) {
    const auto bytes = static_cast<int>(std::min<std::size_t>(reason.size(), 16384));
    const auto count = bytes == 0 ? 0 : MultiByteToWideChar(CP_UTF8, 0, reason.data(), bytes, nullptr, 0);
    std::wstring details(static_cast<std::size_t>(count), L'\0');
    if (count != 0) MultiByteToWideChar(CP_UTF8, 0, reason.data(), bytes, details.data(), count);
    if (details.empty()) details = L"未知錯誤";
    std::wstring text = L"無法載入模型或初始化後端服務。\n\n";
    if (!model.empty()) text += L"模型路徑：\n" + model.native() + L"\n\n";
    text += L"原因：\n" + details + L"\n\n請確認模型與字表完整。按「確定」後關閉後端。";
    return text;
}

void show_startup_error(std::string_view reason, const std::filesystem::path& model) noexcept {
    constexpr UINT flags = MB_OK | MB_ICONERROR | MB_TASKMODAL | MB_SETFOREGROUND;
    try {
        const auto text = startup_error_text(reason, model);
        MessageBoxW(nullptr, text.c_str(), startup_error_title, flags);
    } catch (...) {
        MessageBoxW(nullptr, L"後端服務啟動失敗。請確認模型與字表完整，再重新啟動。",
            startup_error_title, flags);
    }
}

} // namespace llavon::service
