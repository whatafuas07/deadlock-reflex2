#pragma once
#include "dx_formats.h"
#include <cstdint>

struct ID3D11Texture2D;

struct HandoffTexture {
    ID3D11Texture2D* id = nullptr; // identity only, never dereferenced here
    uint32_t width = 0;
    uint32_t height = 0;
    DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
};

// finds the moment between deadlock's finished 3d image and the first hud draw call.
//
// frame structure, traced live in the hideout, the hero sandbox, the shop and a full match:
//   1. g-buffer: 4-5 full-size targets with the scene depth
//   2. the scene depth is copied to a second texture, which the later passes use
//   3. lighting, translucents, enemy outlines, tone mapping
//   4. last post-processing pass into the final colour target, no depth bound
//   5. the final colour target is bound again, now with the depth copy                          -> armed
//        a. enemies behind walls: their fill samples a full-size r8 mask and belongs to the scene (its outline is already in it)
//        b. everything else is hud: health bars, world panels, then panorama after clearing the depth copy
//
// every on...() reports a call the game is about to make. when it returns true, color() has to be warped before that call is
// executed. that happens at most once per frame.
class PreHudHandoff {
public:
    void resize(uint32_t width, uint32_t height) {
        width_ = width;
        height_ = height;
        beginFrame();
    }

    void beginFrame() {
        state_ = State::Idle;
        color_ = boundDepth_ = sceneDepth_ = sceneDepthCopy_ = nullptr;
    }

    bool onSetRenderTargets(uint32_t count, const HandoffTexture& rt0, const HandoffTexture& depth) {
        if (state_ == State::Done) return false;
        if (state_ == State::Armed) {
            const bool unchanged = count == 1 && rt0.id == color_ && depth.id == boundDepth_;
            return !unchanged && fire();
        }
        const bool fullDepth = isFullSize(depth) && depthSrvFormat(depth.format) != DXGI_FORMAT_UNKNOWN;
        if (count >= 4 && fullDepth) {
            state_ = State::Scene;
            sceneDepth_ = depth.id;
            sceneDepthCopy_ = nullptr;
            color_ = nullptr;
            return false;
        }
        if (state_ != State::Scene || count != 1 || !isFullSize(rt0) || typedColorFormat(rt0.format) == DXGI_FORMAT_UNKNOWN) {
            return false;
        }
        if (!depth.id) {
            color_ = rt0.id;
        } else if (fullDepth && rt0.id == color_) {
            boundDepth_ = depth.id;
            state_ = State::Armed;
        }
        return false;
    }

    // ps0 = texture in the first pixel shader slot
    bool onDraw(const HandoffTexture& ps0) {
        const bool sceneComposite = isFullSize(ps0) && (ps0.format == DXGI_FORMAT_R8_TYPELESS || ps0.format == DXGI_FORMAT_R8_UNORM);
        return state_ == State::Armed && !sceneComposite && fire();
    }

    bool onClearDepth(ID3D11Texture2D* depth) {
        if (state_ == State::Scene && depth == sceneDepthCopy_) sceneDepthCopy_ = nullptr;
        return state_ == State::Armed && (depth == boundDepth_ || depth == sceneDepth_) && fire();
    }

    // copy or resolve between two textures
    bool onCopy(ID3D11Texture2D* dst, ID3D11Texture2D* src) {
        if (state_ == State::Scene && src && src == sceneDepth_) sceneDepthCopy_ = dst;
        return state_ == State::Armed && src == color_ && fire();
    }

    // copies and depth clears matter from the first g-buffer pass on, draw calls only while armed
    bool tracking() const { return state_ == State::Scene || state_ == State::Armed; }
    bool armed() const { return state_ == State::Armed; }
    bool done() const { return state_ == State::Done; }

    // final colour target, and a depth buffer that certainly holds this frame's 3d scene
    ID3D11Texture2D* color() const { return color_; }
    ID3D11Texture2D* depth() const { return boundDepthIsScene() ? boundDepth_ : sceneDepth_; }
    bool boundDepthIsScene() const { return boundDepth_ == sceneDepthCopy_ || boundDepth_ == sceneDepth_; }

private:
    enum class State : uint8_t { Idle, Scene, Armed, Done };

    bool isFullSize(const HandoffTexture& t) const { return t.id && t.width == width_ && t.height == height_; }
    bool fire() {
        state_ = State::Done;
        return true;
    }

    uint32_t width_ = 0;
    uint32_t height_ = 0;
    State state_ = State::Idle;
    ID3D11Texture2D* color_ = nullptr;
    ID3D11Texture2D* boundDepth_ = nullptr;
    ID3D11Texture2D* sceneDepth_ = nullptr;
    ID3D11Texture2D* sceneDepthCopy_ = nullptr;
};
