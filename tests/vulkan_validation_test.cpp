#include "vulkan_smoke.hpp"

#include <cstdio>
#include <stdexcept>
#include <string_view>

namespace {

void inject_messages(pirates::smoke::VulkanValidationLog& log) {
    const pirates::smoke::VulkanLoader loader;
    const auto instance = loader.create_instance({}, nullptr, &log);
    const auto messenger = log.watch(instance);
    using Severity = vk::DebugUtilsMessageSeverityFlagBitsEXT;
    constexpr auto type = vk::DebugUtilsMessageTypeFlagBitsEXT::eGeneral;
    const vk::DebugUtilsMessengerCallbackDataEXT message{
        .pMessageIdName = "pirates-validation-self-test",
        .pMessage = "Synthetic Vulkan debug message",
    };
    instance.submitDebugUtilsMessageEXT(Severity::eInfo, type, message);
    log.require_clean();
    instance.submitDebugUtilsMessageEXT(Severity::eWarning, type, message);
    instance.submitDebugUtilsMessageEXT(Severity::eError, type, message);
}

} // namespace

int main() {
    try {
        pirates::smoke::VulkanValidationLog log;
        if (!log.enabled()) {
            throw std::runtime_error("Set PIRATES_VULKAN_VALIDATION=1 for the validation messenger test");
        }
        inject_messages(log);
        try {
            log.require_clean();
        } catch (const std::runtime_error& error) {
            if (std::string_view(error.what()) == "Vulkan validation reported 1 warning(s) and 1 error(s)") {
                std::puts("PASS: validation warnings and errors fail the check, and INFO messages are ignored");
                return 0;
            }
            throw;
        }
        throw std::runtime_error("The validation check accepted an injected warning and error");
    } catch (const std::exception& error) {
        std::fprintf(stderr, "%s\n", error.what());
        return 1;
    }
}
