// Windows' own Direct3D 9. The library is the one in the system's folder, whatever lies beside a game, and its window
// is never shown, activated or given the focus.
#include "player.hpp"

#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>

#include <d3d9.h>
#include <d3d9on12.h>

#include <cstring>
#include <utility>

namespace replay {
namespace {

// Every method takes at most this many arguments with its object. On x64 each is a register or an eight-byte stack
// slot that the caller owns, and the only float among them, Clear's depth, is on the stack.
static_assert(sizeof(void*) == 8, "the virtual tables are called by the x64 convention");
constexpr std::size_t most = 12;
template<std::size_t... Index>
std::uint32_t invoke(void* method, const std::array<std::uint64_t, most>& words, std::index_sequence<Index...>) {
    using Method = HRESULT(STDMETHODCALLTYPE*)(decltype(static_cast<void>(Index), std::uint64_t{})...);
    return static_cast<std::uint32_t>(reinterpret_cast<Method>(method)(words[Index]...));
}

class SystemDevice final : public Device {
public:
    SystemDevice(std::uint32_t width, std::uint32_t height, std::uint32_t format, SystemKind kind) {
        std::array<wchar_t, MAX_PATH> folder{};
        GetSystemDirectoryW(folder.data(), static_cast<UINT>(folder.size()));
        const std::wstring path = std::wstring(folder.data()) + L"\\d3d9.dll";
        library_ = LoadLibraryExW(path.c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
        std::array<wchar_t, MAX_PATH> loaded{};
        if (!library_ || !GetModuleFileNameW(library_, loaded.data(), static_cast<DWORD>(loaded.size())) ||
            _wcsicmp(loaded.data(), path.c_str()) != 0) {
            throw Failure("the system's d3d9.dll cannot be loaded");
        }
        const auto function = [&]<class Function>(Function& result, const char* name) {
            const auto address = GetProcAddress(library_, name);
            static_assert(sizeof(result) == sizeof(address));
            std::memcpy(&result, &address, sizeof(result));
            return result != nullptr;
        };
        if (kind == SystemKind::on12) {
            PFN_Direct3DCreate9On12 create{};
            D3D9ON12_ARGS arguments{};
            arguments.Enable9On12 = TRUE;
            factory_ = function(create, "Direct3DCreate9On12") ? create(D3D_SDK_VERSION, &arguments, 1) : nullptr;
        } else {
            IDirect3D9*(WINAPI * create)(UINT){};
            factory_ = function(create, "Direct3DCreate9") ? create(D3D_SDK_VERSION) : nullptr;
        }
        if (!factory_) {
            throw Failure("Direct3DCreate9 failed");
        }
        WNDCLASSW type{};
        type.lpfnWndProc = DefWindowProcW;
        type.hInstance = GetModuleHandleW(nullptr);
        type.lpszClassName = L"PiratesD3d9Replay";
        RegisterClassW(&type);
        window_ = CreateWindowExW(WS_EX_NOACTIVATE | WS_EX_TOOLWINDOW, type.lpszClassName, L"", WS_POPUP, 0, 0, 16, 16,
                                  nullptr, nullptr, type.hInstance, nullptr);
        if (!window_) {
            throw Failure("no window");
        }
        D3DPRESENT_PARAMETERS parameters{};
        parameters.BackBufferWidth = width;
        parameters.BackBufferHeight = height;
        parameters.BackBufferFormat = static_cast<D3DFORMAT>(format);
        parameters.BackBufferCount = 1;
        parameters.SwapEffect = D3DSWAPEFFECT_DISCARD;
        parameters.hDeviceWindow = window_;
        parameters.Windowed = TRUE;
        parameters.PresentationInterval = D3DPRESENT_INTERVAL_IMMEDIATE;
        const DWORD processing = kind == SystemKind::software ? D3DCREATE_SOFTWARE_VERTEXPROCESSING : D3DCREATE_HARDWARE_VERTEXPROCESSING;
        const auto result = factory_->CreateDevice(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, window_,
                                                   processing | D3DCREATE_FPU_PRESERVE | D3DCREATE_NOWINDOWCHANGES,
                                                   &parameters, &device_);
        if (FAILED(result)) {
            throw Failure("CreateDevice failed with " + hresult(static_cast<std::uint32_t>(result)));
        }
        D3DADAPTER_IDENTIFIER9 adapter{};
        factory_->GetAdapterIdentifier(D3DADAPTER_DEFAULT, 0, &adapter);
        const auto& version = adapter.DriverVersion;
        name_ = (kind == SystemKind::on12 ? "over Direct3D 12, " : "") + std::string(adapter.Description) + ", " + adapter.Driver + " " +
                std::to_string(HIWORD(version.HighPart)) + "." + std::to_string(LOWORD(version.HighPart)) + "." +
                std::to_string(HIWORD(version.LowPart)) + "." + std::to_string(LOWORD(version.LowPart));
    }
    ~SystemDevice() override {
        for (const auto& [id, object] : objects_) {
            object->Release();
        }
        if (device_) {
            device_->Release();
        }
        factory_->Release();
        DestroyWindow(window_);
    }

    std::uint32_t call(std::uint32_t, std::uint32_t slot, std::uint32_t object, std::span<const Arg> args) override {
        IUnknown* const target = object ? find(object) : device_;
        if (!target) {
            return static_cast<std::uint32_t>(D3DERR_INVALIDCALL);
        }
        std::array<std::uint64_t, most> words{};
        words[0] = reinterpret_cast<std::uint64_t>(target);
        IUnknown* fresh{};
        std::uint32_t id{};
        for (std::size_t index = 0; index < args.size() && index + 1 < most; ++index) {
            const auto& arg = args[index];
            auto& word = words[index + 1];
            switch (arg.kind) {
            case Arg::Kind::value: word = arg.value; break;
            case Arg::Kind::object: {
                auto* const found = find(arg.value);
                if (!found) {
                    return static_cast<std::uint32_t>(D3DERR_INVALIDCALL);
                }
                word = reinterpret_cast<std::uint64_t>(found);
                break;
            }
            case Arg::Kind::bytes: word = reinterpret_cast<std::uint64_t>(arg.bytes.data()); break;
            case Arg::Kind::output: word = reinterpret_cast<std::uint64_t>(arg.result.data()); break;
            case Arg::Kind::created:
                word = reinterpret_cast<std::uint64_t>(&fresh);
                id = arg.value;
                break;
            case Arg::Kind::null: break;
            }
        }
        void** const table = *reinterpret_cast<void***>(target);
        const auto result = invoke(table[slot], words, std::make_index_sequence<most>{});
        if (fresh) {
            if (auto* const old = std::exchange(objects_[id], fresh)) {
                old->Release();
            }
        }
        return result;
    }
    void forget(std::uint32_t object) override {
        if (const auto entry = objects_.find(object); entry != objects_.end()) {
            entry->second->Release();
            objects_.erase(entry);
        }
    }
    Locked lock(std::uint32_t type, std::uint32_t object, std::uint32_t face, std::uint32_t level,
                const std::array<std::uint32_t, 6>* box, std::uint32_t flags) override {
        auto* const target = find(object);
        D3DLOCKED_RECT locked{};
        D3DLOCKED_BOX locked_box{};
        HRESULT result = D3DERR_INVALIDCALL;
        RECT rect{};
        const RECT* area{};
        if (box) {
            rect = {static_cast<LONG>((*box)[0]), static_cast<LONG>((*box)[1]), static_cast<LONG>((*box)[2]),
                    static_cast<LONG>((*box)[3])};
            area = &rect;
        }
        switch (target ? type : 0) {
        case 3: result = static_cast<IDirect3DSurface9*>(target)->LockRect(&locked, area, flags); break;
        case 4: result = static_cast<IDirect3DTexture9*>(target)->LockRect(level, &locked, area, flags); break;
        case 8:
            result = static_cast<IDirect3DCubeTexture9*>(target)->LockRect(static_cast<D3DCUBEMAP_FACES>(face), level,
                                                                           &locked, area, flags);
            break;
        case 9: {
            const D3DBOX part = box ? D3DBOX{(*box)[0], (*box)[1], (*box)[2], (*box)[3], (*box)[4], (*box)[5]} : D3DBOX{};
            result = static_cast<IDirect3DVolumeTexture9*>(target)->LockBox(level, &locked_box, box ? &part : nullptr, flags);
            return FAILED(result) ? Locked{} : Locked{static_cast<std::byte*>(locked_box.pBits),
                static_cast<std::uint32_t>(locked_box.RowPitch), static_cast<std::uint32_t>(locked_box.SlicePitch)};
        }
        default: break;
        }
        return FAILED(result) ? Locked{} : Locked{static_cast<std::byte*>(locked.pBits),
                                                  static_cast<std::uint32_t>(locked.Pitch), 0};
    }
    void unlock(std::uint32_t type, std::uint32_t object, std::uint32_t face, std::uint32_t level) override {
        auto* const target = find(object);
        switch (type) {
        case 3: static_cast<IDirect3DSurface9*>(target)->UnlockRect(); break;
        case 4: static_cast<IDirect3DTexture9*>(target)->UnlockRect(level); break;
        case 8: static_cast<IDirect3DCubeTexture9*>(target)->UnlockRect(static_cast<D3DCUBEMAP_FACES>(face), level); break;
        default: static_cast<IDirect3DVolumeTexture9*>(target)->UnlockBox(level); break;
        }
    }
    std::byte* lock_buffer(std::uint32_t type, std::uint32_t object, std::uint32_t offset, std::uint32_t size,
                           std::uint32_t flags) override {
        auto* const target = find(object);
        void* bytes{};
        const auto result = !target ? D3DERR_INVALIDCALL
            : type == 5 ? static_cast<IDirect3DVertexBuffer9*>(target)->Lock(offset, size, &bytes, flags)
                        : static_cast<IDirect3DIndexBuffer9*>(target)->Lock(offset, size, &bytes, flags);
        return FAILED(result) ? nullptr : static_cast<std::byte*>(bytes);
    }
    void unlock_buffer(std::uint32_t type, std::uint32_t object) override {
        auto* const target = find(object);
        if (type == 5) {
            static_cast<IDirect3DVertexBuffer9*>(target)->Unlock();
        } else {
            static_cast<IDirect3DIndexBuffer9*>(target)->Unlock();
        }
    }
    std::string name() const override { return name_; }

private:
    IUnknown* find(std::uint32_t object) const {
        const auto entry = objects_.find(object);
        return entry == objects_.end() ? nullptr : entry->second;
    }

    HMODULE library_{};
    HWND window_{};
    IDirect3D9* factory_{};
    IDirect3DDevice9* device_{};
    std::map<std::uint32_t, IUnknown*> objects_;
    std::string name_;
};

} // namespace

std::unique_ptr<Device> make_system_device(std::uint32_t width, std::uint32_t height, std::uint32_t format,
                                           SystemKind kind) {
    return std::make_unique<SystemDevice>(width, height, format, kind);
}

} // namespace replay
