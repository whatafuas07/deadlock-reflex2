#pragma once
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <dxgi1_4.h>
#include <wrl/client.h>
#include <cstdint>
#include <initializer_list>
#include <string>

struct NVSDK_NGX_Parameter;
struct NVSDK_NGX_Handle;

struct WarpRequest {
    ID3D11Texture2D* srcColorRT = nullptr;   // pure 3d hudless render target (e.g. r8g8b8a8_typeless)
    ID3D11Texture2D* srcDepth = nullptr;     // complete 3d reverse-z depth (e.g. r24g8_typeless)
    float yawRightDeg = 0.0f;                // positive = camera turned right (world shifts left)
    float pitchUpDeg = 0.0f;                 // positive = camera pitched up (world shifts down)
    float cameraPitchUpRad = 0.0f;           // current camera elevation (+up, radians) for exact world-up yaw
    float orbitBack = 0.0f;                  // units the camera hangs behind the pivot it turns around (see cameraorbit); 0 = turns on the spot
    float orbitRight = 0.0f;                 // units it hangs to the right of the pivot
    float fovYDeg = 109.8f;
    float aspect = 1.1852f;
    float customP00 = 0.0f;                  // optional auto-detected p[0][0] (>0 to use)
    float customP11 = 0.0f;                  // optional auto-detected p[1][1] (>0 to use)
    float zNear = 7.0f;                      // deadlock reverse-z near plane (hammer units, verified 7.0)
    bool  depthInverted = true;              // source 2 uses reverse-z (usereversedepth 1)
    bool  nearMaskEnabled = false;
    float nearMaskDepth = 0.055f;
};

struct WarpTelemetry {
    bool     ready = false;
    uint32_t width = 0;
    uint32_t height = 0;
    uint64_t totalWarps = 0;
    uint64_t totalSkips = 0;
    float    lastGpuMs = 0.0f;
    float    avgGpuMs = 0.0f;
    bool     inputsCopied = false;           // colour or depth could not be read by shaders and had to be copied first
    std::string status = "Not initialized";
    std::string runtimePath;
};

class LatewarpDX11 {
public:
    ~LatewarpDX11() { shutdown(); }

    bool init(ID3D11Device* device, IDXGIAdapter* adapter, const std::wstring& searchDir);
    bool warpPreHud(ID3D11DeviceContext* ctx, const WarpRequest& req);
    void releaseSwapchainResources();
    void shutdown();

    bool isReady() const { return ready_; }
    ID3D11Device* device() const { return device_; }
    const WarpTelemetry& telemetry() const { return telem_; }

    // pure math helper (exposed for unit tests)
    static void buildWarpMatrices(float yawRightDeg, float pitchUpDeg, float fovYDeg, float aspect,
                                  float customP00, float customP11,
                                  float outTargetView[16], float outRenderedView[16], float outProj[16],
                                  float zNear = 7.0f, float cameraPitchUpRad = 0.0f,
                                  float orbitBack = 0.0f, float orbitRight = 0.0f);

private:
    struct ShaderTexture { // written by one of our shaders, read by the next one or by the dll
        Microsoft::WRL::ComPtr<ID3D11Texture2D> texture;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
        Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> uav;
    };
    struct ShaderBuffer {
        Microsoft::WRL::ComPtr<ID3D11Buffer> buffer;
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
        Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> uav;
    };
    struct GameTextureView {
        ID3D11Texture2D* texture = nullptr; // kept alive by srv
        Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> srv;
    };

    bool ensureResources(ID3D11DeviceContext* ctx, uint32_t w, uint32_t h, DXGI_FORMAT colorFmt, DXGI_FORMAT depthFmt);
    bool compileShader(const char* source, const char* define, Microsoft::WRL::ComPtr<ID3D11ComputeShader>& shader);
    void initShaders();
    void setConstantParameters();
    bool ensureCopy(DXGI_FORMAT format, Microsoft::WRL::ComPtr<ID3D11Texture2D>& copy);
    void createShaderTexture(uint32_t w, uint32_t h, DXGI_FORMAT format, ShaderTexture& t);
    void createShaderBuffer(uint32_t count, UINT misc, ShaderBuffer& b);
    ID3D11ShaderResourceView* viewOf(ID3D11Texture2D* texture, DXGI_FORMAT format, GameTextureView& cached);
    bool runShader(ID3D11DeviceContext* ctx, ID3D11ComputeShader* shader, ID3D11Buffer* constants,
                   std::initializer_list<ID3D11ShaderResourceView*> inputs, std::initializer_list<ID3D11UnorderedAccessView*> outputs,
                   uint32_t threadsX, uint32_t threadsY, ID3D11Buffer* groupCounts = nullptr);
    bool dispatchNearMask(ID3D11DeviceContext* ctx, ID3D11Texture2D* depth, float threshold);
    void mendOrbitEdges(ID3D11DeviceContext* ctx, ID3D11Texture2D* color, ID3D11Texture2D* depth, const WarpRequest& req);
    void pollGpuTiming(ID3D11DeviceContext* ctx);

    ID3D11Device* device_ = nullptr; // non-owning
    NVSDK_NGX_Parameter* params_ = nullptr;
    NVSDK_NGX_Handle* feature_ = nullptr;
    bool ngxInitialized_ = false;
    bool ready_ = false;

    uint32_t width_ = 0;
    uint32_t height_ = 0;
    DXGI_FORMAT colorFmt_ = DXGI_FORMAT_UNKNOWN;
    DXGI_FORMAT depthFmt_ = DXGI_FORMAT_UNKNOWN;
    uint32_t frameId_ = 0;

    Microsoft::WRL::ComPtr<ID3D11Texture2D> colorCopy_; // both only exist while the game's textures cannot be read directly
    Microsoft::WRL::ComPtr<ID3D11Texture2D> depthCopy_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> warpOutput_;
    Microsoft::WRL::ComPtr<ID3D11UnorderedAccessView> outputUav_;
    ShaderTexture noWarpMask_;
    ShaderTexture edges_;          // for the edges around the hero: largest jump and nearest depth per 8x8 tile,
    ShaderBuffer tiles_;           // the tiles to repair
    ShaderBuffer tileArguments_;   // and how many there are
    GameTextureView depthView_;
    GameTextureView colorView_;
    Microsoft::WRL::ComPtr<ID3D11ComputeShader> maskCS_, measureCS_, selectCS_, mendCS_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> maskCB_, edgesCB_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> pointSampler_;

    // non-blocking 4-slot gpu timestamp ring buffer
    static constexpr int kTimerSlots = 4;
    Microsoft::WRL::ComPtr<ID3D11Query> qDisjoint_[kTimerSlots];
    Microsoft::WRL::ComPtr<ID3D11Query> qStart_[kTimerSlots];
    Microsoft::WRL::ComPtr<ID3D11Query> qEnd_[kTimerSlots];
    bool qInFlight_[kTimerSlots]{};
    int qWriteIdx_ = 0;

    float targetView_[16]{};
    float renderedView_[16]{};
    float proj_[16]{};

    WarpTelemetry telem_;
};
