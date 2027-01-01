#include "vulkan_smoke.hpp"
#include "vulkan_replay_capture.hpp"

#ifdef _WIN32
#include "win32_presenter.hpp"
#endif

#include <algorithm>
#include <array>
#include <charconv>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>

static_assert(sizeof(void*) == 8, "The native target requires a 64-bit host.");

namespace pirates::smoke {

static std::uint32_t readback_memory_type(const vk::raii::PhysicalDevice& device, std::uint32_t allowed) {
    constexpr auto required = vk::MemoryPropertyFlagBits::eHostVisible |
                              vk::MemoryPropertyFlagBits::eHostCoherent;
    const auto memory = device.getMemoryProperties();
    for (std::uint32_t index = 0; index < memory.memoryTypeCount; ++index) {
        if ((allowed & (1u << index)) && (memory.memoryTypes[index].propertyFlags & required) == required) {
            return index;
        }
    }
    throw std::runtime_error("No host-coherent memory type compatible with the smoke-test buffer");
}

static void verify_queue(const vk::raii::PhysicalDevice& physical, std::uint32_t family, const DebugUtils& debug) {
    const auto device = create_device(physical, family);
    const auto queue = device.getQueue(family, 0);

    constexpr std::uint32_t pattern = 0x13579BDF;
    std::array<std::uint32_t, 64> actual{};
    constexpr vk::DeviceSize size = sizeof(actual);
    vk::raii::DeviceMemory memory{nullptr};
    const vk::raii::Buffer buffer{device, vk::BufferCreateInfo{
        .size = size,
        .usage = vk::BufferUsageFlagBits::eTransferDst,
    }};
    debug.name(device, *buffer, "Queue smoke test readback buffer");
    const auto requirements = buffer.getMemoryRequirements();
    memory = device.allocateMemory(vk::MemoryAllocateInfo{
        .allocationSize = requirements.size,
        .memoryTypeIndex = readback_memory_type(physical, requirements.memoryTypeBits),
    });
    buffer.bindMemory(*memory, 0);

    const auto pool = device.createCommandPool(vk::CommandPoolCreateInfo{.queueFamilyIndex = family});
    const auto commands = device.allocateCommandBuffers(vk::CommandBufferAllocateInfo{
        .commandPool = *pool,
        .commandBufferCount = 1,
    });
    const auto& command = commands.front();
    debug.name(device, *command, "Queue smoke test transfer command buffer");
    command.begin(vk::CommandBufferBeginInfo{.flags = vk::CommandBufferUsageFlagBits::eOneTimeSubmit});
    {
        const DebugUtils::ScopedLabel pass(debug, command, "Queue smoke test fill");
        command.fillBuffer(*buffer, 0, size, pattern);
    }
    const vk::MemoryBarrier2 barrier{
        .srcStageMask = vk::PipelineStageFlagBits2::eAllTransfer,
        .srcAccessMask = vk::AccessFlagBits2::eTransferWrite,
        .dstStageMask = vk::PipelineStageFlagBits2::eHost,
        .dstAccessMask = vk::AccessFlagBits2::eHostRead,
    };
    command.pipelineBarrier2(vk::DependencyInfo{.memoryBarrierCount = 1, .pMemoryBarriers = &barrier});
    command.end();

    const auto fence = device.createFence({});
    const vk::CommandBufferSubmitInfo command_info{.commandBuffer = *command};
    const vk::SubmitInfo2 submit{.commandBufferInfoCount = 1, .pCommandBufferInfos = &command_info};
    queue.submit2(submit, *fence);
    if (device.waitForFences(*fence, VK_TRUE, 5'000'000'000) != vk::Result::eSuccess) {
        device.waitIdle();
        throw std::runtime_error("Vulkan queue submission timed out");
    }

    const auto data = memory.mapMemory(0, size);
    std::memcpy(actual.data(), data, size);
    memory.unmapMemory();
    if (!std::ranges::all_of(actual, [](std::uint32_t word) { return word == pattern; })) {
        throw std::runtime_error("Vulkan readback did not match the submitted pattern");
    }
}

static std::string verify_adapter(VulkanValidationLog& validation) {
    const VulkanLoader loader;
    bool debug_enabled = false;
    const auto instance = loader.create_instance({}, &debug_enabled, &validation);
    const auto messenger = validation.watch(instance);
    const DebugUtils debug(debug_enabled);
    for (const auto& device : instance.enumeratePhysicalDevices()) {
        if (const auto adapter = find_graphics_queue(device)) {
            verify_queue(device, adapter->queue_family, debug);
            return adapter->properties.deviceName.data();
        }
    }
    throw std::runtime_error("No Vulkan 1.3 hardware graphics queue with synchronization2 found");
}

} // namespace pirates::smoke

#ifdef _WIN32
namespace pirates::smoke {

void run_presentation(const PresentationOptions& options, std::uint64_t frames, bool exercise_resize,
                      std::optional<PresentationExtent> initial_client);
void run_bgra_presentation();

} // namespace pirates::smoke
#endif

namespace {

#ifdef _WIN32
using CliChar = wchar_t;
#else
using CliChar = char;
#endif
using CliArgument = std::basic_string_view<CliChar>;

bool matches(CliArgument argument, std::string_view option) {
    return std::ranges::equal(argument, option);
}

std::uint32_t parse_unsigned(CliArgument text, int base = 10) {
    // The numeric grammar uses ASCII even when Windows passes a wide command line.
    std::string digits(text.size(), '\0');
    std::ranges::transform(text, digits.begin(), [](CliChar character) {
        return static_cast<unsigned>(character) <= 127 ? static_cast<char>(character) : '\0';
    });
    std::uint32_t number{};
    const auto [end, error] = std::from_chars(digits.data(), digits.data() + digits.size(), number, base);
    if (error != std::errc{} || end != digits.data() + digits.size()) {
        throw std::invalid_argument("Expected an unsigned 32-bit integer");
    }
    return number;
}

void capture_replay_cli(CliArgument state, const std::filesystem::path& output) {
    const auto prefix = state.substr(0, 2);
    const bool hex = matches(prefix, "0x") || matches(prefix, "0X");
    const auto value = hex ? parse_unsigned(state.substr(2), 16) : parse_unsigned(state);
    if (output.empty()) {
        throw std::invalid_argument("Replay capture requires an output path");
    }
    const auto frame = pirates::smoke::capture_replay_frame(value);
    pirates::smoke::write_replay_ppm(output, frame);
    const auto hash = pirates::smoke::hash_replay_frame(frame);
    std::printf("PASS: Vulkan replay capture %ux%u RGBA hash %016llx\n", frame.width, frame.height,
                static_cast<unsigned long long>(hash));
}

#ifdef _WIN32
void run_presentation_cli(int argc, wchar_t* argv[]) {
    pirates::smoke::PresentationOptions options;
    std::uint32_t frames = 1;
    bool exercise_resize = false;
    std::optional<std::uint32_t> width;
    std::optional<std::uint32_t> height;
    for (int index = 2; index < argc; ++index) {
        const std::wstring_view flag(argv[index]);
        if (flag == L"--histogram") {
            options.histogram = true;
        } else if (flag == L"--exercise-resize") {
            exercise_resize = true;
        } else if (flag == L"--frames" || flag == L"--fps" || flag == L"--frames-in-flight" ||
                   flag == L"--width" || flag == L"--height") {
            if (++index == argc) {
                throw std::invalid_argument("Missing value for a presentation option");
            }
            const auto number = parse_unsigned(argv[index]);
            if (flag == L"--frames") {
                frames = number;
            } else if (flag == L"--fps") {
                if (number > 1000) {
                    throw std::invalid_argument("--fps must be between 0 and 1000");
                }
                options.max_fps = number;
            } else if (flag == L"--width") {
                width = number;
            } else if (flag == L"--height") {
                height = number;
            } else {
                if (number != 2 && number != 3) {
                    throw std::invalid_argument("--frames-in-flight must be 2 or 3");
                }
                options.frames_in_flight = number;
            }
        } else {
            throw std::invalid_argument("Unknown presentation option");
        }
    }
    if (width.has_value() != height.has_value()) {
        throw std::invalid_argument("--width and --height must be specified together");
    }
    std::optional<pirates::smoke::PresentationExtent> initial_client;
    if (width) {
        initial_client = pirates::smoke::PresentationExtent{*width, *height};
    }
    pirates::smoke::run_presentation(options, frames, exercise_resize, initial_client);
}
#endif

} // namespace

#ifdef _WIN32
int wmain(int argc, wchar_t* argv[]) {
#else
int main(int argc, char* argv[]) {
#endif
    constexpr auto usage =
        "Usage: PiratesVulkanSmoke\n"
        "       PiratesVulkanSmoke --capture-replay UINT32 OUTPUT.ppm\n"
#ifdef _WIN32
        "       PiratesVulkanSmoke --present [--frames N] [--fps N]\n"
        "                          [--width PIXELS --height PIXELS]\n"
        "                          [--frames-in-flight 2|3] [--histogram] [--exercise-resize]\n"
        "       PiratesVulkanSmoke --exercise-wsi-recovery [--present-fences|--core-wsi]\n"
        "       PiratesVulkanSmoke --exercise-bgra-present\n"
#endif
        "Replay state can be decimal or hexadecimal with a 0x prefix.\n"
        "Set PIRATES_VULKAN_VALIDATION=1 to enable Vulkan validation.\n";
    try {
        const CliArgument option = argc >= 2 ? CliArgument(argv[1]) : CliArgument{};
        if (matches(option, "--help") && argc == 2) {
            std::fputs(usage, stdout);
            return 0;
        }
#ifdef _WIN32
        if (matches(option, "--exercise-bgra-present") && argc == 2) {
            pirates::smoke::run_bgra_presentation();
            return 0;
        }
        if (matches(option, "--exercise-wsi-recovery")) {
            using Mode = pirates::smoke::WsiRecoveryMode;
            auto mode = Mode::all;
            if (argc == 3 && matches(argv[2], "--present-fences")) {
                mode = Mode::present_fences_allowed;
            } else if (argc == 3 && matches(argv[2], "--core-wsi")) {
                mode = Mode::core_wsi;
            } else if (argc != 2) {
                throw std::invalid_argument("Select at most one WSI recovery mode");
            }
            pirates::smoke::run_swapchain_recovery_diagnostic(mode);
            return 0;
        }
#endif
        if (matches(option, "--capture-replay")) {
            if (argc != 4) {
                throw std::invalid_argument("Replay capture requires a state and an output path");
            }
            capture_replay_cli(argv[2], argv[3]);
            return 0;
        }
        const bool present = matches(option, "--present");
        if (argc != 1 && !present) {
            std::fputs(usage, stderr);
            return 2;
        }

        if (present) {
#ifdef _WIN32
            run_presentation_cli(argc, argv);
            return 0;
#else
            throw std::runtime_error("The swapchain smoke test requires Windows");
#endif
        }

        pirates::smoke::VulkanValidationLog validation;
        const auto adapter = pirates::smoke::verify_adapter(validation);
        validation.require_clean();
        std::printf("PASS: 64-bit Vulkan 1.3 queue submission and readback on %s\n", adapter.c_str());
        return 0;
    } catch (const std::invalid_argument& error) {
        std::fprintf(stderr, "%s\n", error.what());
        std::fputs(usage, stderr);
        return 2;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "Vulkan smoke test failed: %s\n", error.what());
        return 1;
    }
}
