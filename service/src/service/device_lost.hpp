#pragma once

#include <windows.h>
#include <vulkan/vulkan_core.h>

#include <iostream>
#include <string_view>
#include <system_error>

namespace llavon::service {

inline constexpr UINT device_lost_exit_code = static_cast<UINT>(VK_ERROR_DEVICE_LOST);

inline bool is_device_lost(const std::error_code& error) noexcept {
    return error.value() == VK_ERROR_DEVICE_LOST &&
           std::string_view(error.category().name()) == "vk::Result";
}

[[noreturn]] inline void crash_on_device_lost(const std::system_error& error) noexcept {
    std::cerr << "[ERR] fatal: inference device lost: " << error.what() << std::endl;
    TerminateProcess(GetCurrentProcess(), device_lost_exit_code);
    __fastfail(FAST_FAIL_FATAL_APP_EXIT);
}

}  // namespace llavon::service
