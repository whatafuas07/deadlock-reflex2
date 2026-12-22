#pragma once
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include "config.h"
#include "latewarp_dx11.h"
#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

struct OverlayStats {
    uint32_t width = 0;
    uint32_t height = 0;
    bool     exclusiveFullscreen = false;
    float    fps = 0.0f;
    bool     windowFocused = false;
    bool     osCursorVisible = false;
    bool     cameraActive = false;
    bool     hudHandoffSeen = false;
    bool     autoProjActive = false;
    float    autoP00 = 0.0f;
    float    autoP11 = 0.0f;
    float    autoZNear = 7.0f;
    float    autoPitchDeg = 0.0f;
    float    zoomScale = 1.0f;
    float    orbitBack = 0.0f;
    float    orbitRight = 0.0f;
    float    measuredSensitivity = 0.0f; // 0 = not measured yet
    int64_t  lastRawDx = 0;
    int64_t  lastRawDy = 0;
    double   lastDeltaAgeMs = 0.0;
    uint64_t rawPackets = 0;
    bool     reflexMarkers = false;
    std::wstring iniPath;
};

// imgui belongs to the render thread. input arrives on the window and raw input threads: it is translated there (key state,
// for example, is only right on the thread that got the message) and replayed into imgui by render().
class UiOverlay {
public:
    // render thread
    bool init(ID3D11Device* device, ID3D11DeviceContext* ctx);
    void onBeforeResize();
    void render(IDXGISwapChain* sc, ID3D11DeviceContext* ctx, ModConfig& cfg,
                const WarpTelemetry& warp, const OverlayStats& stats);
    void shutdown();

    // window thread. returns true when the game must not see the message
    bool handleWndProc(UINT msg, WPARAM wp, LPARAM lp, bool osCursorVisible);

    // raw input thread, while the panel is open and the os cursor hidden (mid-gameplay)
    void onRawMenuMouse(LONG dx, LONG dy, USHORT buttonFlags, SHORT wheelDelta);

    bool isMenuOpen() const { return menuOpen_.load(std::memory_order_acquire); }
    void setMenuOpen(bool open);
    bool shouldSuppressGameRawMouse(bool osCursorVisible) const {
        return menuOpen_.load(std::memory_order_acquire) && !osCursorVisible;
    }

private:
    struct InputEvent {
        enum Type : uint8_t { MenuOpened, MenuClosed, ToggleEnabled, MousePos, MouseMove, MouseButton, MouseWheel, Key, Char, Focus };
        Type  type;
        int   code;   // imguikey or utf-16 code unit
        bool  down;   // pressed / focused
        float x, y;   // position, raw counts or wheel steps
    };

    void queueInput(InputEvent::Type type, int code = 0, bool down = false, float x = 0.0f, float y = 0.0f);
    void replayInput(ModConfig& cfg, const OverlayStats& stats);
    bool ensureBackbufferRtv(IDXGISwapChain* sc);
    void applyTheme();

    bool initialized_ = false;
    std::atomic<bool> menuOpen_{false};
    std::atomic<bool> wantCaptureMouse_{false};
    std::atomic<bool> wantCaptureKeyboard_{false};
    std::atomic<bool> showMenuButton_{true};
    std::atomic<int>  menuHotkey_{0x77};   // vk_f8
    std::atomic<int>  toggleHotkey_{0x78}; // vk_f9

    std::mutex inputMtx_;
    std::vector<InputEvent> input_;

    // render thread only
    std::chrono::steady_clock::time_point lastFrame_{};
    float cursorX_ = 0.0f;
    float cursorY_ = 0.0f;
    float savedTimer_ = 0.0f;
    float toastTimer_ = 0.0f;
    std::string toastText_;

    ID3D11Device* device_ = nullptr;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> bbRtv_;
    uint32_t rtvW_ = 0, rtvH_ = 0;
};
