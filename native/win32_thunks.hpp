#pragma once

#include "d3d9_host.hpp"
#include "host_window_message.hpp"
#include "pe32_image.hpp"
#include "win32_clock.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <stop_token>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

namespace pirates {

struct X86MemoryRegion {
    std::uint32_t address;
    std::span<std::byte> bytes;
    bool writable = true;
};

// The D3D9 front end shares these (recomp/runtime/gfx/d3d9).
using X86MemoryAccess = d3d9::GuestAccess;
using X86FaultAccess = d3d9::GuestFaultAccess;
using X86MemoryFault = d3d9::GuestFault;

class X86Memory {
public:
    // Region descriptors and backing bytes must outlive this view.
    explicit X86Memory(std::span<const X86MemoryRegion> regions);
    X86Memory(std::span<const X86MemoryRegion> regions, const std::vector<X86MemoryRegion>& file_views);
    [[nodiscard]] std::span<const std::byte> read(std::uint32_t address, std::size_t size) const;
    [[nodiscard]] std::span<std::byte> write(std::uint32_t address, std::size_t size) const;
    // Win32 strings stay below 32768 bytes. text() is bounded only by its memory region, like a CRT string.
    [[nodiscard]] std::string_view string(std::uint32_t address) const;
    [[nodiscard]] std::string_view text(std::uint32_t address) const;
    [[nodiscard]] std::wstring wide_string(std::uint32_t address) const;

private:
    const X86MemoryRegion& region_at(X86FaultAccess access) const;
    std::span<const X86MemoryRegion> regions_;
    const std::vector<X86MemoryRegion>* file_views_{};
};

struct X86ThreadState {
    std::uint32_t eax{};
    std::uint32_t esp{};
    std::uint32_t eip{};
    std::uint32_t last_error{};
};

struct X86WindowMessage {
    std::uint32_t window;
    std::uint32_t message;
    std::uint32_t wparam;
    std::int32_t lparam;
    std::uint32_t time;
    std::int32_t x;
    std::int32_t y;
};

class Win32Media;
class Win32D3d9;
class Win32Resources;
class Win32Trace;

struct Win32ThunkDescription {
    std::string_view module;
    Pe32ImportSymbol symbol;
    std::string_view interface_name{};
};

struct Win32ThunkOptions {
    // A relative path is resolved from the configured data directory.
    std::filesystem::path registry_file{};
    std::shared_ptr<Win32Clock> clock{};
    bool headless_diagnostics = false;
    std::shared_ptr<Win32Resources> resources{};
    // Optional per-run trace. The caller keeps it alive for this thunk table.
    Win32Trace* trace{};
    // Opt-in D3D9 dispatch. The caller also binds Win32D3d9::imports() in its guest image.
    std::shared_ptr<Win32D3d9> d3d9{};
};

class Win32Thunks {
public:
    // May be called on the presenter thread while this thunk table is alive.
    [[nodiscard]] bool post_host_window_message(std::uint32_t guest_window, const HostWindowMessage& message);

    // Snapshot of this sandbox's live top-level guest windows, independent of caller thread and focus.
    [[nodiscard]] bool owns_live_top_level_window(std::uint32_t guest_window) const;

    // Routes presenter input to the primary top-level guest window. A host close queues thread quit.
    void post_primary_host_window_message(const HostWindowMessage& message);

    // A synthetic keyboard needs the primary window's place, a queue check, and TranslateMessage's character
    // ahead of the messages that are already queued. These use the calling thread's queue.
    struct PrimaryWindow {
        std::uint32_t window;
        std::int32_t client_x;
        std::int32_t client_y;
    };
    [[nodiscard]] std::optional<PrimaryWindow> primary_window() const;
    [[nodiscard]] bool thread_message_pending() const;
    void post_translated_message(const X86WindowMessage& message);

    // Window visibility only changes the value that a later call returns. Nothing for an unknown window.
    [[nodiscard]] std::optional<bool> exchange_window_visibility(std::uint32_t guest_window, bool visible);
    [[nodiscard]] bool has_live_window() const;

    struct WindowDispatch {
        std::uint32_t procedure;
        X86WindowMessage message;
    };
    // Plans a DispatchMessageA call whose window has a registered guest procedure. The caller runs the procedure
    // and completes the call. Any other call returns nullopt and belongs to invoke().
    [[nodiscard]] std::optional<WindowDispatch> plan_window_dispatch(const X86ThreadState& thread,
                                                                     const X86Memory& memory);

    using MessageHandler = std::function<std::int32_t(const X86WindowMessage&)>;

    explicit Win32Thunks(const std::filesystem::path& data_directory, MessageHandler handler = {},
                         std::shared_ptr<Win32Media> media = {}, Win32ThunkOptions options = {});
    ~Win32Thunks();
    Win32Thunks(const Win32Thunks&) = delete;
    Win32Thunks& operator=(const Win32Thunks&) = delete;

    [[nodiscard]] static std::span<const Pe32ImportThunk> imports() noexcept;
    // Resolve a guest ANSI path within the configured data root and take a bounded read-only snapshot.
    [[nodiscard]] std::optional<std::vector<std::byte>> read_sandbox_file(
        std::string_view guest_path, std::size_t max_bytes) const;
    // Bind only with a mapper that copies the supplied bytes into guest read-only, non-executable pages.
    // The caller owns the pages and keeps both callbacks alive until the thunk table is destroyed.
    static constexpr std::size_t file_view_limit = 128 * 1024 * 1024;
    using ReadOnlyFileMapper = std::function<std::uint32_t(std::span<const std::byte>)>;
    using FileViewUnmapper = std::function<bool(std::uint32_t)>;
    [[nodiscard]] static std::span<const Pe32ImportThunk> file_mapping_imports() noexcept;
    void configure_file_mappings(ReadOnlyFileMapper map, FileViewUnmapper unmap);
    [[nodiscard]] bool com_initialized() const;
    // Attach once before dispatch, with a dedicated, writable guest mapping that outlives the table.
    // Bind Win32ProcessHeap::imports() only when the caller supplies this arena.
    void configure_process_heap(std::uint32_t guest_base, std::span<std::byte> arena);
    // Bind this optional import list only after choosing a main guest image to configure before dispatch.
    [[nodiscard]] static std::span<const Pe32ImportThunk> main_module_imports() noexcept;
    // Headless diagnostics may supply an absolute launch path for an image directly in the data root.
    void configure_main_module(std::uint32_t guest_base, std::wstring name);
    // Registers a DLL that the caller mapped next to the main image, for GetModuleHandleA.
    void add_guest_module(std::uint32_t guest_base, std::wstring basename);
    struct WaitTimeout {
        std::span<const std::uint32_t> handles;
        std::uint32_t milliseconds;
        bool wait_all;
    };
    using WaitTimeoutReporter = std::function<void(const WaitTimeout&)>;

    // Configure before dispatch. The reporter may run concurrently and the handles span
    // is valid only during the callback. Nonblocking polls do not invoke the reporter.
    void configure_wait_timeout_reporter(WaitTimeoutReporter reporter);

    using GuestThreadExecutor = std::function<std::uint32_t(
        std::stop_token stop, std::uint32_t entry, std::uint32_t parameter, std::uint32_t guest_thread_id)>;

    class GuestThreadContext {
    public:
        ~GuestThreadContext();
        GuestThreadContext(const GuestThreadContext&) = delete;
        GuestThreadContext& operator=(const GuestThreadContext&) = delete;
        [[nodiscard]] std::uint32_t id() const noexcept;

    private:
        friend class Win32Thunks;
        GuestThreadContext(const void* owner, std::uint32_t id);
        class Impl;
        std::unique_ptr<Impl> impl_;
    };

    // The executor serializes context use and destroys each context before the thunk table.
    // Scopes select identity, TLS, CRT random state, cursor and COM depth during Win32 calls.
    [[nodiscard]] std::unique_ptr<GuestThreadContext> create_guest_thread_context();
    void with_guest_thread_context(GuestThreadContext& context, const std::function<void()>& execute);

    // The active guest thread context, or the main guest thread outside one.
    [[nodiscard]] std::uint32_t current_guest_thread_id() const noexcept;
    // The absolute ANSI path that GetCurrentDirectoryA reports.
    [[nodiscard]] std::string guest_current_directory() const;

    struct CooperativeWaitPoll {
        std::uint32_t result;
        std::uint32_t error{};
        bool supported{true};
    };

    // Probe a headless wait without sleeping. A successful poll consumes a signal exactly once.
    // The scheduler can retry WAIT_TIMEOUT. Mutex ownership follows the active guest thread context.
    [[nodiscard]] CooperativeWaitPoll poll_cooperative_wait(std::span<const std::uint32_t> handles, bool wait_all);
    // True while another guest thread holds the section, so entering it now would block the host thread.
    [[nodiscard]] bool critical_section_would_block(std::uint32_t address) const;

    // A cooperative thread's handle joins the ordinary table for headless waits and CloseHandle.
    // Completion signals it and abandons mutexes the thread still owns.
    [[nodiscard]] std::uint32_t create_guest_thread_handle(GuestThreadContext& context);
    [[nodiscard]] bool is_guest_thread_handle(const GuestThreadContext& context, std::uint32_t handle) const;
    void complete_guest_thread(GuestThreadContext& context);

    // Bind only when an executor is configured before dispatch. The executor owns guest
    // stack/CPU setup, is safe to invoke concurrently and must return on shutdown.
    // Workers keep their executor alive. Any borrowed state must outlive worker shutdown.
    [[nodiscard]] static std::span<const Pe32ImportThunk> guest_thread_imports() noexcept;
    void configure_guest_thread_executor(GuestThreadExecutor executor, std::size_t max_workers = 64);

    // The controlling thread calls this before destroying any borrowed worker state.
    // Shutdown is cooperative, joins workers without holding the table lock, and is final.
    // Serialize calls to shutdown and destruction. A worker must call neither.
    void shutdown_guest_threads() noexcept;

    [[nodiscard]] std::optional<Win32ThunkDescription> describe(std::uint32_t guest_address) const noexcept;

    // ESP points at an x86 return address followed by 32-bit arguments.
    // Unknown EIP returns false. An invalid stack frame throws X86MemoryFault before dispatch.
    // When requested, reports a media method that returned E_NOTIMPL.
    bool invoke(X86ThreadState& thread, const X86Memory& memory, bool* unimplemented = nullptr);

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace pirates
