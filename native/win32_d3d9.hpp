#pragma once

#include "win32_thunks.hpp"

#include <string>
#include <vector>

namespace pirates {

struct Win32D3d9AdapterIdentity {
    std::string description = "Pirates Direct3D9 surface bridge";
    std::uint32_t vendor_id{};
    std::uint32_t device_id{};
};

struct Win32D3d9DisplayMode {
    std::uint32_t width;
    std::uint32_t height;
    std::uint32_t refresh_rate;
    std::uint32_t format;
    bool operator==(const Win32D3d9DisplayMode&) const = default;
};

struct Win32D3d9Rect {
    std::int32_t left;
    std::int32_t top;
    std::int32_t right;
    std::int32_t bottom;

    bool operator==(const Win32D3d9Rect&) const = default;
};

struct Win32D3d9SurfaceDesc {
    std::uint32_t width;
    std::uint32_t height;
    std::uint32_t format;
    bool depth_stencil{};
    bool discardable{};
    bool implicit_color{};
};

enum class Win32D3d9Filter { none, point, linear };

struct Win32D3d9StretchRect {
    std::optional<Win32D3d9Rect> source_rect;
    std::optional<Win32D3d9Rect> destination_rect;
    Win32D3d9Filter filter;
};

class Win32D3d9Surface {
public:
    virtual ~Win32D3d9Surface() = default;
};

class Win32D3d9Backend {
public:
    virtual ~Win32D3d9Backend() = default;
    // A null allocation reports an unavailable surface. The bridge owns successful results.
    virtual std::unique_ptr<Win32D3d9Surface> create_surface(const Win32D3d9SurfaceDesc& description) = 0;
    // Return the raw 32-bit HRESULT and retain resources for any submitted work internally.
    virtual std::uint32_t stretch_rect(Win32D3d9Surface& source, Win32D3d9Surface& destination,
                                       const Win32D3d9StretchRect& request) = 0;
    [[nodiscard]] virtual bool supports_surface_format(std::uint32_t, bool) const { return false; }
    [[nodiscard]] virtual bool supports_attachment_pair(std::uint32_t, std::uint32_t) const { return false; }
    // Nullopt indicates that this backend has no paired-attachment operation.
    virtual std::optional<std::uint32_t> clear_attachment_pair(Win32D3d9Surface&, Win32D3d9Surface&) { return {}; }
};

// The bridge serializes dispatch to its dedicated writable x86 arena and backend.
// The backend must be exclusive to the bridge during dispatch and must not reenter it.
// Concurrent callers keep their object references live and use stacks and outputs disjoint
// from each other and from the arena. The bridge and memory must outlive all calls.
// An opted-in backend can provide implicit windowed attachments. The bridge
// has no swapchain presentation, textures, or raster pipeline.
class Win32D3d9 {
public:
    Win32D3d9(std::uint32_t arena_address, std::uint32_t arena_size, std::shared_ptr<Win32D3d9Backend> backend);
    Win32D3d9(std::uint32_t arena_address, std::uint32_t arena_size, std::shared_ptr<Win32D3d9Backend> backend,
              Win32D3d9AdapterIdentity adapter);
    Win32D3d9(std::uint32_t arena_address, std::uint32_t arena_size, std::shared_ptr<Win32D3d9Backend> backend,
              Win32D3d9AdapterIdentity adapter, std::vector<Win32D3d9DisplayMode> display_modes);
    Win32D3d9(std::uint32_t arena_address, std::uint32_t arena_size, std::shared_ptr<Win32D3d9Backend> backend,
              Win32D3d9AdapterIdentity adapter, std::vector<Win32D3d9DisplayMode> display_modes,
              std::optional<Win32D3d9DisplayMode> current_display_mode);
    ~Win32D3d9();
    Win32D3d9(const Win32D3d9&) = delete;
    Win32D3d9& operator=(const Win32D3d9&) = delete;

    // An opted-in caller binds these exports and installs the bridge in Win32ThunkOptions.
    // Win32Thunks::imports() remains the export table for default runs.
    [[nodiscard]] static std::span<const Pe32ImportThunk> imports() noexcept;
    [[nodiscard]] static std::span<const std::uint32_t> thunk_pages() noexcept;
    [[nodiscard]] static std::optional<Win32ThunkDescription> describe(std::uint32_t address) noexcept;
    bool invoke(X86ThreadState& thread, const X86Memory& memory);

private:
    class Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace pirates
