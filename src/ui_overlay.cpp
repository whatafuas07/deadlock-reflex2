#include "ui_overlay.h"
#include "dx_formats.h"
#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <windowsx.h>
#include <algorithm>
#include <cmath>
#include <cstdio>

// defined in imgui_impl_win32.cpp (a plain lookup). the rest of that backend must run on the window thread and is not used
ImGuiKey ImGui_ImplWin32_KeyEventToImGuiKey(WPARAM wParam, LPARAM lParam);

using Microsoft::WRL::ComPtr;

namespace {

// nothing may stay pressed while the overlay cannot see the release. an unfinished click is dropped, not completed
void cancelInput() {
    ImGuiIO& io = ImGui::GetIO();
    io.ClearEventsQueue();
    io.ClearInputKeys();
    io.ClearInputMouse();
}

} // namespace

bool UiOverlay::init(ID3D11Device* device, ID3D11DeviceContext* ctx) {
    if (initialized_) return true;
    if (!device || !ctx) return false;
    device_ = device;

    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    ImGui::GetIO().IniFilename = nullptr; // don't clutter deadlock directory with imgui.ini

    applyTheme();
    ImGui_ImplDX11_Init(device_, ctx);
    initialized_ = true;
    return true;
}

void UiOverlay::applyTheme() {
    ImGuiStyle& st = ImGui::GetStyle();
    st.WindowRounding = 8.0f;
    st.FrameRounding = 5.0f;
    st.GrabRounding = 4.0f;
    st.PopupRounding = 6.0f;
    st.WindowPadding = ImVec2(14.0f, 12.0f);
    st.FramePadding = ImVec2(8.0f, 5.0f);
    st.ItemSpacing = ImVec2(8.0f, 7.0f);
    st.WindowBorderSize = 1.0f;

    ImVec4* c = st.Colors;
    c[ImGuiCol_WindowBg]         = ImVec4(0.08f, 0.09f, 0.11f, 0.94f);
    c[ImGuiCol_Border]           = ImVec4(0.46f, 0.72f, 0.00f, 0.55f); // nvidia reflex green accent
    c[ImGuiCol_TitleBg]          = ImVec4(0.06f, 0.07f, 0.09f, 0.98f);
    c[ImGuiCol_TitleBgActive]    = ImVec4(0.11f, 0.15f, 0.09f, 0.98f);
    c[ImGuiCol_FrameBg]          = ImVec4(0.14f, 0.16f, 0.20f, 0.95f);
    c[ImGuiCol_FrameBgHovered]   = ImVec4(0.20f, 0.24f, 0.28f, 1.00f);
    c[ImGuiCol_FrameBgActive]    = ImVec4(0.25f, 0.32f, 0.20f, 1.00f);
    c[ImGuiCol_CheckMark]        = ImVec4(0.55f, 0.92f, 0.08f, 1.00f);
    c[ImGuiCol_SliderGrab]       = ImVec4(0.46f, 0.78f, 0.05f, 1.00f);
    c[ImGuiCol_SliderGrabActive] = ImVec4(0.60f, 0.95f, 0.12f, 1.00f);
    c[ImGuiCol_Button]           = ImVec4(0.18f, 0.22f, 0.25f, 0.95f);
    c[ImGuiCol_ButtonHovered]    = ImVec4(0.36f, 0.58f, 0.08f, 0.95f);
    c[ImGuiCol_ButtonActive]     = ImVec4(0.46f, 0.76f, 0.08f, 0.95f);
    c[ImGuiCol_Header]           = ImVec4(0.22f, 0.34f, 0.10f, 0.80f);
    c[ImGuiCol_HeaderHovered]    = ImVec4(0.32f, 0.50f, 0.12f, 0.90f);
    c[ImGuiCol_Separator]        = ImVec4(0.26f, 0.30f, 0.34f, 0.65f);
}

void UiOverlay::onBeforeResize() {
    bbRtv_.Reset();
    rtvW_ = 0;
    rtvH_ = 0;
    if (initialized_) {
        ImGui_ImplDX11_InvalidateDeviceObjects();
    }
}

void UiOverlay::setMenuOpen(bool open) {
    bool prev = menuOpen_.exchange(open, std::memory_order_acq_rel);
    if (prev != open) queueInput(open ? InputEvent::MenuOpened : InputEvent::MenuClosed);
}

bool UiOverlay::ensureBackbufferRtv(IDXGISwapChain* sc) {
    ComPtr<ID3D11Texture2D> bb;
    if (FAILED(sc->GetBuffer(0, IID_PPV_ARGS(&bb))) || !bb) return false;
    D3D11_TEXTURE2D_DESC d{};
    bb->GetDesc(&d);
    if (bbRtv_ && rtvW_ == d.Width && rtvH_ == d.Height) return true;
    bbRtv_.Reset();
    D3D11_RENDER_TARGET_VIEW_DESC rtvd{};
    rtvd.Format = backbufferRtvFormat(d.Format);
    rtvd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
    if (FAILED(device_->CreateRenderTargetView(bb.Get(), &rtvd, &bbRtv_))) return false;
    rtvW_ = d.Width;
    rtvH_ = d.Height;
    return true;
}

void UiOverlay::queueInput(InputEvent::Type type, int code, bool down, float x, float y) {
    std::lock_guard<std::mutex> lk(inputMtx_);
    if (!input_.empty() && input_.back().type == type) { // mice report far more often than frames are drawn
        InputEvent& last = input_.back();
        if (type == InputEvent::MousePos) {
            last.x = x;
            last.y = y;
            return;
        }
        if (type == InputEvent::MouseMove) {
            last.x += x;
            last.y += y;
            return;
        }
    }
    if (input_.size() < 1024) input_.push_back({ type, code, down, x, y });
}

bool UiOverlay::handleWndProc(UINT msg, WPARAM wp, LPARAM lp, bool osCursorVisible) {
    if (!initialized_) return false;

    const bool keyDown = (msg == WM_KEYDOWN || msg == WM_SYSKEYDOWN) && (lp & (1 << 30)) == 0; // no auto-repeat
    const bool keyUp   = (msg == WM_KEYUP || msg == WM_SYSKEYUP);
    const bool altHeld = (msg == WM_SYSKEYDOWN && (lp & (1 << 29)) != 0); // alt+f9 starts a recording in nvidia's app
    if (keyDown && !altHeld) {
        if ((int)wp == menuHotkey_.load(std::memory_order_relaxed) || wp == VK_INSERT) {
            setMenuOpen(!isMenuOpen());
            return true;
        }
        if ((int)wp == toggleHotkey_.load(std::memory_order_relaxed)) {
            queueInput(InputEvent::ToggleEnabled);
            return true;
        }
        if (isMenuOpen() && wp == VK_ESCAPE) {
            setMenuOpen(false);
            return true;
        }
    }

    const bool open = isMenuOpen();
    const bool pillActive = (!open && osCursorVisible && showMenuButton_.load(std::memory_order_relaxed));
    if (!open && !pillActive) return false;

    // while the os cursor is hidden sdl3 keeps moving it to the screen centre: only raw mouse counts are used then
    const bool isMouseMsg = (msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST);
    if (osCursorVisible) {
        switch (msg) {
        case WM_MOUSEMOVE:
            queueInput(InputEvent::MousePos, 0, false, (float)GET_X_LPARAM(lp), (float)GET_Y_LPARAM(lp));
            break;
        case WM_LBUTTONDOWN:
        case WM_LBUTTONDBLCLK:
            queueInput(InputEvent::MouseButton, 0, true);
            break;
        case WM_LBUTTONUP:
            queueInput(InputEvent::MouseButton, 0, false);
            break;
        case WM_MOUSEWHEEL:
            queueInput(InputEvent::MouseWheel, 0, false, 0.0f, (float)GET_WHEEL_DELTA_WPARAM(wp) / (float)WHEEL_DELTA);
            break;
        }
    }

    if (open) {
        if (keyDown || keyUp) {
            queueInput(InputEvent::Key, ImGuiMod_Ctrl, GetKeyState(VK_CONTROL) < 0);
            queueInput(InputEvent::Key, ImGuiMod_Shift, GetKeyState(VK_SHIFT) < 0);
            queueInput(InputEvent::Key, ImGuiMod_Alt, GetKeyState(VK_MENU) < 0);
            const ImGuiKey key = ImGui_ImplWin32_KeyEventToImGuiKey(wp, lp);
            if (key != ImGuiKey_None) queueInput(InputEvent::Key, key, keyDown);
        } else if (msg == WM_CHAR) {
            queueInput(InputEvent::Char, (int)wp);
        } else if (msg == WM_SETFOCUS || msg == WM_KILLFOCUS) {
            queueInput(InputEvent::Focus, 0, msg == WM_SETFOCUS);
        }

        // swallow all mouse messages and imgui-captured keyboard messages while settings panel is open
        if (isMouseMsg) return true;
        return wantCaptureKeyboard_.load(std::memory_order_relaxed) &&
               (msg == WM_KEYDOWN || msg == WM_KEYUP || msg == WM_CHAR);
    }
    return wantCaptureMouse_.load(std::memory_order_relaxed) &&
           (msg == WM_LBUTTONDOWN || msg == WM_LBUTTONUP || msg == WM_LBUTTONDBLCLK);
}

void UiOverlay::onRawMenuMouse(LONG dx, LONG dy, USHORT buttonFlags, SHORT wheelDelta) {
    if (dx != 0 || dy != 0) queueInput(InputEvent::MouseMove, 0, false, (float)dx, (float)dy);
    if (buttonFlags & RI_MOUSE_LEFT_BUTTON_DOWN) queueInput(InputEvent::MouseButton, 0, true);
    if (buttonFlags & RI_MOUSE_LEFT_BUTTON_UP) queueInput(InputEvent::MouseButton, 0, false);
    if (buttonFlags & RI_MOUSE_WHEEL) queueInput(InputEvent::MouseWheel, 0, false, 0.0f, (float)wheelDelta / (float)WHEEL_DELTA);
}

void UiOverlay::replayInput(ModConfig& cfg, const OverlayStats& stats) {
    std::vector<InputEvent> events;
    {
        std::lock_guard<std::mutex> lk(inputMtx_);
        events.swap(input_);
    }

    ImGuiIO& io = ImGui::GetIO();
    for (const InputEvent& e : events) {
        switch (e.type) {
        case InputEvent::MenuOpened:
            if (!stats.osCursorVisible) { // mid-gameplay: a software cursor starts in the middle of the screen
                cursorX_ = (float)stats.width * 0.5f;
                cursorY_ = (float)stats.height * 0.5f;
                io.AddMousePosEvent(cursorX_, cursorY_);
            }
            break;
        case InputEvent::MenuClosed:
            cfg.testYawDeg = 0.0f;
            cfg.testPitchDeg = 0.0f;
            cancelInput();
            io.AddMousePosEvent(cursorX_, cursorY_); // the pill may appear right under it
            break;
        case InputEvent::ToggleEnabled:
            cfg.enabled = !cfg.enabled;
            toastText_ = cfg.enabled ? "NVIDIA Reflex 2 Frame Warp: ON" : "NVIDIA Reflex 2 Frame Warp: OFF";
            toastTimer_ = 2.0f;
            break;
        case InputEvent::MousePos:
            cursorX_ = e.x;
            cursorY_ = e.y;
            io.AddMousePosEvent(cursorX_, cursorY_);
            break;
        case InputEvent::MouseMove:
            cursorX_ = std::max(0.0f, std::min((float)stats.width - 1.0f, cursorX_ + e.x));
            cursorY_ = std::max(0.0f, std::min((float)stats.height - 1.0f, cursorY_ + e.y));
            io.AddMousePosEvent(cursorX_, cursorY_);
            break;
        case InputEvent::MouseButton: io.AddMouseButtonEvent(ImGuiMouseButton_Left, e.down); break;
        case InputEvent::MouseWheel:  io.AddMouseWheelEvent(e.x, e.y); break;
        case InputEvent::Key:         io.AddKeyEvent((ImGuiKey)e.code, e.down); break;
        case InputEvent::Char:        io.AddInputCharacterUTF16((ImWchar16)e.code); break;
        case InputEvent::Focus:       io.AddFocusEvent(e.down); break;
        }
    }
}

void UiOverlay::render(IDXGISwapChain* sc, ID3D11DeviceContext* ctx, ModConfig& cfg,
                       const WarpTelemetry& warp, const OverlayStats& stats) {
    if (!initialized_ || !sc || !ctx) return;

    // publish hotkey & pill visibility settings atomically for wndproc thread
    menuHotkey_.store(cfg.menuHotkey, std::memory_order_relaxed);
    toggleHotkey_.store(cfg.toggleHotkey, std::memory_order_relaxed);
    showMenuButton_.store(cfg.showMenuButtonWhenCursor, std::memory_order_relaxed);

    replayInput(cfg, stats); // also mid-gameplay with nothing on screen: that is when f9 is used most

    const bool open = isMenuOpen();
    const bool drawPill  = (!open && stats.osCursorVisible && stats.windowFocused && cfg.showMenuButtonWhenCursor);
    const bool drawBadge = (!open && stats.cameraActive && cfg.showGameplayBadge);
    const bool drawToast = (toastTimer_ > 0.0f);
    if (!open && !drawPill && !drawBadge && !drawToast) {
        cancelInput();
        wantCaptureMouse_.store(false, std::memory_order_relaxed);
        wantCaptureKeyboard_.store(false, std::memory_order_relaxed);
        return;
    }
    if (!ensureBackbufferRtv(sc)) return;

    ImGuiIO& io = ImGui::GetIO();
    const auto now = std::chrono::steady_clock::now();
    // the last overlay frame can be minutes old: without the upper limit a toast would expire in its first frame
    io.DeltaTime = std::max(1e-4f, std::min(0.1f, std::chrono::duration<float>(now - lastFrame_).count()));
    lastFrame_ = now;
    io.DisplaySize = ImVec2((float)rtvW_, (float)rtvH_);
    io.MouseDrawCursor = (open && !stats.osCursorVisible); // software cursor when menu is open in game
    ImGui_ImplDX11_NewFrame();
    ImGui::NewFrame();

    if (drawToast) {
        toastTimer_ -= io.DeltaTime;
        ImGui::SetNextWindowPos(ImVec2(rtvW_ * 0.5f, 24.0f), ImGuiCond_Always, ImVec2(0.5f, 0.0f));
        ImGui::SetNextWindowBgAlpha(0.88f);
        ImGui::Begin("##r2_toast", nullptr,
            ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
            ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav);
        ImGui::TextColored(cfg.enabled ? ImVec4(0.55f, 0.95f, 0.10f, 1.0f) : ImVec4(0.95f, 0.45f, 0.30f, 1.0f),
                           "%s", toastText_.c_str());
        ImGui::End();
    }

    // clickable button in menus/hideout
    if (drawPill) {
        ImGui::SetNextWindowPos(ImVec2(14.0f, 96.0f), ImGuiCond_Always);
        ImGui::SetNextWindowBgAlpha(0.86f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(8.0f, 6.0f));
        ImGui::Begin("##r2_pill", nullptr,
            ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
            ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing);
        const char* stateTag = !warp.ready ? "INIT" : (cfg.enabled ? "ON" : "OFF");
        ImVec4 dotCol = !warp.ready ? ImVec4(0.95f, 0.70f, 0.15f, 1.0f)
                      : (cfg.enabled ? ImVec4(0.48f, 0.92f, 0.08f, 1.0f) : ImVec4(0.75f, 0.30f, 0.25f, 1.0f));
        ImGui::TextColored(dotCol, "[*]");
        ImGui::SameLine(0.0f, 6.0f);
        char btnLabel[64];
        snprintf(btnLabel, sizeof(btnLabel), "Reflex 2: %s  [F8]", stateTag);
        if (ImGui::Button(btnLabel)) {
            setMenuOpen(true);
        }
        ImGui::End();
        ImGui::PopStyleVar();
    }

    // optional gameplay status badge (off by default)
    if (drawBadge) {
        ImGui::SetNextWindowPos(ImVec2(12.0f, 12.0f), ImGuiCond_Always);
        ImGui::SetNextWindowBgAlpha(0.60f);
        ImGui::Begin("##r2_badge", nullptr,
            ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
            ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav);
        ImGui::TextColored(cfg.enabled && warp.ready ? ImVec4(0.55f, 0.95f, 0.10f, 1.0f) : ImVec4(0.8f, 0.4f, 0.3f, 1.0f),
                           "REFLEX 2 %s | %.2f ms", (cfg.enabled && warp.ready) ? "ACTIVE" : "OFF", warp.avgGpuMs);
        ImGui::End();
    }

    // settings panel (f8 / insert)
    if (open) {
        bool windowOpen = true;
        ImGui::SetNextWindowSize(ImVec2(460.0f, 0.0f), ImGuiCond_FirstUseEver);
        ImGui::SetNextWindowPos(ImVec2(rtvW_ * 0.5f, rtvH_ * 0.5f), ImGuiCond_FirstUseEver, ImVec2(0.5f, 0.5f));
        if (ImGui::Begin("Deadlock Reflex 2  (unofficial mod)", &windowOpen,
                         ImGuiWindowFlags_AlwaysAutoResize | ImGuiWindowFlags_NoCollapse)) {
            ImVec4 statusCol = !warp.ready ? ImVec4(0.95f, 0.35f, 0.25f, 1.0f)
                             : !cfg.enabled ? ImVec4(0.85f, 0.75f, 0.25f, 1.0f)
                             : (fabsf(cfg.testYawDeg) > 0.01f || fabsf(cfg.testPitchDeg) > 0.01f)
                                 ? ImVec4(0.48f, 0.95f, 0.10f, 1.0f)
                             : !stats.osCursorVisible
                                 ? ImVec4(0.48f, 0.95f, 0.10f, 1.0f)
                                 : ImVec4(0.45f, 0.80f, 0.95f, 1.0f);
            const char* liveState = !warp.ready ? warp.status.c_str()
                                  : !cfg.enabled ? "DISABLED (Press F9 to enable)"
                                  : (fabsf(cfg.testYawDeg) > 0.01f || fabsf(cfg.testPitchDeg) > 0.01f)
                                      ? "ACTIVE - CALIBRATION TEST WARP"
                                  : !stats.osCursorVisible
                                      ? "ACTIVE (Camera Locked While Settings Panel Open)"
                                      : "READY - Paused while cursor/menu is visible";

            ImGui::TextColored(statusCol, "Status: %s", liveState);
            ImGui::Separator();

            // master toggle
            if (ImGui::Checkbox("Enable NVIDIA Reflex 2 Frame Warp  [F9]", &cfg.enabled)) {
                toastText_ = cfg.enabled ? "Reflex 2 ON" : "Reflex 2 OFF";
                toastTimer_ = 1.5f;
            }
            float strengthPct = cfg.warpStrength * 100.0f;
            if (ImGui::SliderFloat("Warp Strength", &strengthPct, 0.0f, 100.0f, "%.0f%%")) {
                cfg.warpStrength = strengthPct * 0.01f;
            }

            ImGui::Checkbox("Read the Mouse Later When the GPU Is the Limit", &cfg.lateMouseRead);

            // live telemetry box
            ImGui::Separator();
            ImGui::Text("Pipeline Telemetry");
            ImGui::BulletText("Display: %ux%u %s | %.0f FPS | DX11",
                              stats.width, stats.height,
                              stats.exclusiveFullscreen ? "Exclusive Fullscreen" : "Borderless/Windowed",
                              stats.fps);
            ImGui::BulletText("HUD Protection: %s",
                              stats.hudHandoffSeen ? "PRE-HUD NATIVE (100% Unwarped HUD)" : "Waiting for 3D scene...");
            ImGui::BulletText("GPU Warp Time: %.3f ms (avg %.3f ms) | Warps: %llu%s",
                              warp.lastGpuMs, warp.avgGpuMs, (unsigned long long)warp.totalWarps, warp.inputsCopied ? " | inputs copied" : "");
            ImGui::BulletText("Sub-Frame Input: dx=%lld dy=%lld | age=%.2f ms | pkts=%llu | sync: %s",
                              (long long)stats.lastRawDx, (long long)stats.lastRawDy,
                              stats.lastDeltaAgeMs, (unsigned long long)stats.rawPackets,
                              stats.reflexMarkers ? "Reflex" : "frame");

            // camera calibration
            ImGui::Separator();
            ImGui::Text("Camera & Sensitivity Calibration (Zero-Stall Live CB)");
            ImGui::Checkbox("Auto-detect Live Projection & Pitch (G-Buffer CB)", &cfg.useAutoProj);
            if (stats.autoProjActive) {
                ImGui::TextColored(ImVec4(0.55f, 0.90f, 0.20f, 1.0f),
                                   "  Live CB: P00=%.4f P11=%.4f zNear=%.1f pitch=%+.1f deg (zoom=%.2fx)",
                                   stats.autoP00, stats.autoP11, stats.autoZNear, stats.autoPitchDeg, stats.zoomScale);
            }
            ImGui::Checkbox("Auto ADS / Sniper Zoom Sensitivity Scaling", &cfg.autoZoomScale);
            ImGui::SliderFloat("Sensitivity Override (0 = Auto)", &cfg.sensOverride, 0.0f, 5.0f,
                               cfg.sensOverride > 0.001f ? "%.3f" : "Auto");
            ImGui::SameLine();
            if (stats.measuredSensitivity > 0.0f) ImGui::TextDisabled("[%.3f, measured]", stats.measuredSensitivity);
            else ImGui::TextDisabled("[%.3f]", cfg.effectiveSensitivity());
            if (cfg.sensOverride > 0.001f) ImGui::SliderFloat("Deadlock Sens Scale", &cfg.deadlockSensScale, 0.5f, 3.0f, "%.2fx");
            ImGui::SliderFloat("Max Warp Clamp (deg)", &cfg.maxWarpDeg, 2.0f, 20.0f, "%.1f deg");

            // what to do with things that are near
            ImGui::Separator();
            ImGui::Checkbox("Follow the Camera's Orbit Around the Hero", &cfg.orbitEnabled);
            ImGui::SameLine();
            ImGui::TextDisabled("[%.0f back, %.0f right]", stats.orbitBack, stats.orbitRight);
            ImGui::Checkbox("Near-Depth Foreground Mask (NoWarpMask)", &cfg.nearMaskEnabled);
            if (cfg.nearMaskEnabled) {
                float approxDist = (cfg.nearMaskDepth > 1e-4f) ? (stats.autoZNear / cfg.nearMaskDepth) : 0.0f;
                char fmtBuf[64];
                snprintf(fmtBuf, sizeof(fmtBuf), "%%.3f (~%.0f units)", approxDist);
                ImGui::SliderFloat("Near Depth Threshold (Rev-Z)", &cfg.nearMaskDepth, 0.015f, 0.25f, fmtBuf);
            }

            // ui options
            ImGui::Separator();
            ImGui::Checkbox("Show 'Reflex 2 [F8]' Button in Menus/Hideout", &cfg.showMenuButtonWhenCursor);
            ImGui::Checkbox("Show Compact Gameplay Status Badge", &cfg.showGameplayBadge);

            // test warp controls
            ImGui::Separator();
            ImGui::Text("Visual Verification (3D Warps, HUD Stays 100%% Still)");
            ImGui::SliderFloat("Test Yaw (deg)", &cfg.testYawDeg, -8.0f, 8.0f, "%+.1f deg");
            ImGui::SliderFloat("Test Pitch (deg)", &cfg.testPitchDeg, -8.0f, 8.0f, "%+.1f deg");
            if (ImGui::Button("Reset Test Warp")) {
                cfg.testYawDeg = 0.0f;
                cfg.testPitchDeg = 0.0f;
            }
            ImGui::SameLine();
            if (ImGui::Button("Save Settings")) {
                if (!stats.iniPath.empty() && saveConfigFile(stats.iniPath, cfg)) {
                    savedTimer_ = 2.0f;
                }
            }
            if (savedTimer_ > 0.0f) {
                savedTimer_ -= io.DeltaTime;
                ImGui::SameLine();
                ImGui::TextColored(ImVec4(0.55f, 0.95f, 0.10f, 1.0f), "Saved!");
            }

            ImGui::Separator();
            ImGui::TextDisabled("Hotkeys: [F8 / Insert] Menu  |  [F9] Toggle Reflex 2");
            ImGui::TextColored(ImVec4(1.0f, 0.45f, 0.30f, 1.0f),
                               "NEVER use this mod online: VAC can ban your account. Sandbox and bots only.");
        }
        ImGui::End();
        if (!windowOpen) {
            setMenuOpen(false);
        }
    }

    // publish capture flags for wndproc thread before render()
    wantCaptureMouse_.store(io.WantCaptureMouse, std::memory_order_relaxed);
    wantCaptureKeyboard_.store(io.WantCaptureKeyboard, std::memory_order_relaxed);

    ImGui::Render();

    // save and restore render targets
    ID3D11RenderTargetView* prevRtvs[8]{};
    ID3D11DepthStencilView* prevDsv = nullptr;
    ctx->OMGetRenderTargets(8, prevRtvs, &prevDsv);

    ID3D11RenderTargetView* rtv = bbRtv_.Get();
    ctx->OMSetRenderTargets(1, &rtv, nullptr);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

    ctx->OMSetRenderTargets(8, prevRtvs, prevDsv);
    for (auto* p : prevRtvs) if (p) p->Release();
    if (prevDsv) prevDsv->Release();
}

void UiOverlay::shutdown() {
    bbRtv_.Reset();
    if (initialized_) {
        ImGui_ImplDX11_Shutdown();
        ImGui::DestroyContext();
        initialized_ = false;
    }
}
