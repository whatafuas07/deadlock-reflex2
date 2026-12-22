#include "latewarp_dx11.h"
#include "config.h"
#include "d3d11_state_guard.h"
#include "dx_formats.h"
#include <nvsdk_ngx.h>
#include <DirectXMath.h>
#include <d3dcompiler.h>
#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <vector>

namespace fs = std::filesystem;
using Microsoft::WRL::ComPtr;
using namespace DirectX;

namespace {

constexpr unsigned long long kDeadlockAppId = 103371621ull;
constexpr unsigned long long kFallbackAppId = 231313132ull;
constexpr NVSDK_NGX_Feature  kLatewarpFeat  = NVSDK_NGX_Feature_Reserved15; // 15

void setSubrect(NVSDK_NGX_Parameter* p, const char* key, uint32_t w, uint32_t h) {
    char name[128];
    snprintf(name, sizeof(name), "%s.Subrect.Base.X", key); p->Set(name, 0u);
    snprintf(name, sizeof(name), "%s.Subrect.Base.Y", key); p->Set(name, 0u);
    snprintf(name, sizeof(name), "%s.Subrect.Width", key);  p->Set(name, w);
    snprintf(name, sizeof(name), "%s.Subrect.Height", key); p->Set(name, h);
}

struct NearMaskCB {
    float threshold;
    uint32_t width;
    uint32_t height;
    float pad;
};

const char* kNearMaskHLSL = R"(
cbuffer MaskParams : register(b0) {
    float threshold;
    uint width;
    uint height;
    float pad;
};
Texture2D<float> gDepth : register(t0);
RWTexture2D<unorm float> gMask : register(u0);
[numthreads(8, 8, 1)]
void main(uint3 dtid : SV_DispatchThreadID) {
    if (dtid.x >= width || dtid.y >= height) return;
    float d = gDepth.Load(int3(dtid.xy, 0));
    // reverse-z: larger depth = closer to camera (near plane = 1.0, far = 0.0)
    gMask[dtid.xy] = (d > threshold) ? 1.0f : 0.0f;
}
)";

struct OrbitEdgesCB {
    XMFLOAT4X4 toRendered;
    float projection[2];
    float size[2];
    float nearest;
    float zNear;
    float pad[2];
};

// circling around the hero uncovers background beside them. nvidia's warp fills that place with a second copy of the hero's edge, and
// the outline deadlock draws around heroes stays behind, because its pixels have the background's depth. three small passes repair that:
//   measure  notes the largest jump in depth between neighbouring pixels and the nearest depth of every 8x8 tile
//   select   lists the tiles whose lines of sight can meet an edge that is near enough to matter, usually a few percent
//   mend     follows the lines of sight of those tiles through the rendered picture. where one passes behind an edge, it shows the
//            background next to that edge. everything near counts as two pixels wider, so that the outline stays on the hero.
const char* kOrbitEdgesHLSL = R"(
cbuffer Params : register(b0) {
    row_major float4x4 toRendered; // view space of the turned camera -> view space of the rendered camera
    float2 projection;             // p[0][0], p[1][1]
    float2 size;                   // of the picture in pixels
    float nearest;                 // 1 / distance at which the search along a line of sight starts
    float zNear;
    float2 pad;
};
SamplerState gPoint : register(s0);

// a line of sight of the turned camera in the rendered picture: at 1 / distance w it passes through the pixel xy, z = 1 / distance there
struct Sight {
    float3 far, towards;
    float3 at(float w) {
        const float3 p = far + w * towards;
        return float3((p.xy / p.z * projection * float2(0.5f, -0.5f) + 0.5f) * size, w / p.z);
    }
};
Sight sightThrough(float2 pixel) {
    Sight s;
    const float2 ndc = pixel / size * float2(2.0f, -2.0f) + float2(-1.0f, 1.0f);
    s.far = mul(float4(ndc / projection, 1.0f, 0.0f), toRendered).xyz;
    s.towards = toRendered[3].xyz;
    return s;
}

// the part of the rendered picture that the lines of sight of a tile cross between 1 / distance `start` and infinity, and the outline's
// width more.
// if a large turn makes that too large for the shared memory of a thread group, the lines of sight start farther away.
#define MAX_TEXELS 1024
#define OUTLINE 2
struct Surroundings {
    float start;
    uint2 first, extent;
};
Surroundings surroundingsOf(uint2 tile, float start) {
    Surroundings r;
    r.start = start;
    r.first = r.extent = 0;
    [loop] for (uint i = 0; i < 10; ++i) {
        float2 low = 1e9f, high = -1e9f;
        [unroll] for (uint corner = 0; corner < 4; ++corner) {
            const Sight s = sightThrough(tile * 8 + uint2(corner & 1, corner >> 1) * 8);
            const float2 a = s.at(r.start).xy, b = s.at(0.0f).xy;
            low = min(low, min(a, b));
            high = max(high, max(a, b));
        }
        r.first = (uint2)clamp(floor(low) - OUTLINE, 0.0f, size - 2.0f);
        r.extent = ((uint2)clamp(floor(high) + OUTLINE, 0.0f, size - 1.0f) - r.first + 2) & ~1u;
        if (r.extent.x * r.extent.y <= MAX_TEXELS) break;
        r.start *= 0.75f;
    }
    return r;
}

#if MEASURE
Texture2D<float> gDepth : register(t0);
RWTexture2D<float2> gEdges : register(u0);
float largest(float4 v) { return max(max(v.x, v.y), max(v.z, v.w)); }
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    // two of every four rows are enough to find the edges, and reading less memory is what makes this fast. the blocks of 2x2 texels
    // overlap with those of the next tiles to the right and below. in a block, w z is the upper and x y the lower row.
    float4 b[3][5], jump = 0.0f, nearest4 = 0.0f;
    uint x, y;
    [unroll] for (y = 0; y < 3; ++y) [unroll] for (x = 0; x < 5; ++x) b[y][x] = gDepth.GatherRed(gPoint, (id.xy * 8.0f + float2(x * 2.0f, y * 4.0f) + 1.0f) / size);
    [unroll] for (y = 0; y < 3; ++y) [unroll] for (x = 0; x < 5; ++x) {
        const float4 c = b[y][x];
        nearest4 = max(nearest4, c);
        jump = max(jump, abs(float4(c.xy - c.wz, c.xw - c.yz)));                             // lower - upper row, left - right column
        if (x < 4) jump.xy = max(jump.xy, abs(c.zy - b[y][x + 1].wx));                       // next block to the right
        if (y < 2) jump.zw = max(jump.zw, abs(c.xy - b[y + 1][x].wz));                       // next block below
    }
    gEdges[id.xy] = float2(largest(jump), largest(nearest4));
}
#elif SELECT
Texture2D<float2> gEdges : register(t0);
RWBuffer<uint> gTiles : register(u0);     // per tile: place, 1 / distance of the nearest thing in its surroundings
RWBuffer<uint> gArguments : register(u1); // of the dispatchindirect call for the tiles, then their number
[numthreads(8, 8, 1)]
void main(uint3 id : SV_DispatchThreadID) {
    if (any(id.xy * 8 >= (uint2)size)) return;
    const Surroundings r = surroundingsOf(id.xy, nearest);
    if (r.extent.x * r.extent.y > MAX_TEXELS) return;
    float2 edges = 0.0f;
    const uint2 last = (r.first + r.extent - 1) >> 3;
    for (uint y = r.first.y >> 3; y <= last.y; ++y) for (uint x = r.first.x >> 3; x <= last.x; ++x) edges = max(edges, gEdges.Load(uint3(x, y, 0)));
    const Sight s = sightThrough(id.xy * 8 + 4.0f);
    if (edges.x / (zNear * r.start) * distance(s.at(r.start).xy, s.at(0.0f).xy) < 1.0f) return; // px by which both sides of the edge come apart
    uint slot, ignored;
    InterlockedAdd(gArguments[3], 1, slot);
    if (slot >= 65535) return; // the most thread groups one call can start
    gTiles[slot * 2] = id.x | id.y << 16;
    gTiles[slot * 2 + 1] = asuint(min(r.start, edges.y / zNear * 1.02f));
    InterlockedMax(gArguments[0], slot + 1, ignored);
}
#else
Buffer<uint> gTiles : register(t0);
Texture2D<float> gDepth : register(t1);
Texture2D<float4> gRendered : register(t2);
RWTexture2D<unorm float4> gWarped : register(u0);
groupshared float own[MAX_TEXELS];     // 1 / distance of every pixel of the surroundings,
groupshared float inRow[MAX_TEXELS];   // of the nearest thing in its row that is not farther from it than an outline is wide,
groupshared float widened[MAX_TEXELS]; // and the same for all directions

[numthreads(8, 8, 1)]
void main(uint3 group : SV_GroupID, uint3 inTile : SV_GroupThreadID, uint index : SV_GroupIndex) {
    const uint packed = gTiles[group.x * 2];
    const uint2 tile = uint2(packed & 0xFFFF, packed >> 16);
    const Surroundings r = surroundingsOf(tile, asfloat(gTiles[group.x * 2 + 1]));
    const uint across = r.extent.x, count = r.extent.x * r.extent.y;
    const float perRow = 1.0f / across;
    [loop] for (uint block = index; block * 4 < count; block += 64) { // of 2x2 texels
        const uint row = (uint)((block + 0.5f) * 2.0f * perRow), column = block - row * (across / 2), at = (row * across + column) * 2;
        const float4 d = gDepth.GatherRed(gPoint, (r.first + uint2(column, row) * 2 + 1.0f) / size) / zNear;
        own[at] = d.w;
        own[at + 1] = d.z;
        own[at + across] = d.x;
        own[at + across + 1] = d.y;
    }
    GroupMemoryBarrierWithGroupSync();
    [loop] for (uint i1 = index; i1 < count; i1 += 64) {
        const uint x = i1 - (uint)((i1 + 0.5f) * perRow) * across;
        float highest = own[i1];
        [unroll] for (uint n = 1; n <= OUTLINE; ++n) highest = max(highest, max(own[i1 - min(n, x)], own[i1 + min(n, across - 1 - x)]));
        inRow[i1] = highest;
    }
    GroupMemoryBarrierWithGroupSync();
    [loop] for (uint i2 = index; i2 < count; i2 += 64) {
        const uint y = (uint)((i2 + 0.5f) * perRow);
        float highest = inRow[i2];
        [unroll] for (uint n = 1; n <= OUTLINE; ++n) highest = max(highest, max(inRow[i2 - min(n, y) * across], inRow[i2 + min(n, r.extent.y - 1 - y) * across]));
        widened[i2] = highest;
    }
    GroupMemoryBarrierWithGroupSync();

    const uint2 pixel = tile * 8 + inTile.xy;
    if (any(pixel >= (uint2)size)) return;
    const Sight s = sightThrough(pixel + 0.5f);
    const float2 way = abs(s.at(r.start).xy - s.at(0.0f).xy);
    const float steps = clamp(ceil(max(way.x, way.y)), 1.0f, 96.0f);
    float surface = 0.0f;
    [loop] for (float i = 0.0f; i <= steps; ++i) {
        const int2 p = clamp((int2)floor(s.at(r.start * (1.0f - i / steps)).xy) - (int2)r.first, 0, (int2)r.extent - 1);
        surface = widened[p.y * across + p.x];
        const float w = r.start * max(1.0f - (i + 0.5f) / steps, 0.0f); // where the line of sight leaves this pixel
        if (surface * (s.far.z + w * s.towards.z) >= w) break;          // surface >= s.at(w).z
    }
    // the line of sight ends at a surface, or because it has just passed behind the edge of something nearer. where does it pass at the
    // distance of that thing? on the thing itself nvidia's warp is right. next to it are its outline and the background to show.
    const float2 source = floor(s.at(surface * s.far.z / (1.0f - surface * s.towards.z)).xy);
    if (any(source < 0.0f) || any(source >= size)) return;
    const int2 q = clamp((int2)source - (int2)r.first, 0, (int2)r.extent - 1);
    if (own[q.y * across + q.x] < 0.93f * surface) gWarped[pixel] = gRendered.Load(int3(source, 0));
}
#endif
)";

std::wstring locateLatewarpDir(const std::wstring& searchDir) {
    std::vector<fs::path> candidates;
    if (!searchDir.empty()) {
        candidates.push_back(fs::path(searchDir));
        candidates.push_back(fs::path(searchDir) / L"runtime");
        candidates.push_back(fs::path(searchDir).parent_path() / L"runtime");
    }
    wchar_t exePath[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, exePath, MAX_PATH)) {
        candidates.push_back(fs::path(exePath).parent_path());
    }

    std::error_code ec;
    for (const auto& dir : candidates) {
        if (fs::is_regular_file(dir / L"nvngx_latewarp.dll", ec)) {
            return dir.wstring();
        }
    }
    return {};
}

} // namespace

void LatewarpDX11::buildWarpMatrices(float yawRightDeg, float pitchUpDeg, float fovYDeg, float aspect,
                                     float customP00, float customP11,
                                     float outTargetView[16], float outRenderedView[16], float outProj[16],
                                     float zNear, float cameraPitchUpRad, float orbitBack, float orbitRight) {
    if (!std::isfinite(yawRightDeg)) yawRightDeg = 0.0f;
    if (!std::isfinite(pitchUpDeg))  pitchUpDeg = 0.0f;
    if (!std::isfinite(fovYDeg) || fovYDeg < 20.0f || fovYDeg > 150.0f) fovYDeg = 109.8f;
    if (!std::isfinite(aspect) || aspect < 0.25f || aspect > 8.0f) aspect = 1280.0f / 1080.0f;
    if (!std::isfinite(zNear) || zNear < 0.01f || zNear > 100.0f) zNear = 7.0f;
    if (!std::isfinite(cameraPitchUpRad)) cameraPitchUpRad = 0.0f;
    if (!(std::fabs(orbitBack) < 500.0f) || !(std::fabs(orbitRight) < 500.0f)) orbitBack = orbitRight = 0.0f;
    constexpr float kMaxPitchRad = 1.55334303f; // 89 deg, where deadlock stops looking up or down
    cameraPitchUpRad = std::max(-kMaxPitchRad, std::min(kMaxPitchRad, cameraPitchUpRad));

    const float zn = zNear;
    const float zf = std::max(zn * 1000.0f, 10000.0f);
    XMMATRIX proj;
    if (customP00 > 0.1f && customP00 < 10.0f && customP11 > 0.1f && customP11 < 10.0f &&
        std::isfinite(customP00) && std::isfinite(customP11)) {
        // reversed-z lh perspective using deadlock's live p[0][0], p[1][1], and real z_near (7.0)
        const float q = zn / (zn - zf);
        XMFLOAT4X4 pm{};
        pm._11 = customP00;
        pm._22 = customP11;
        pm._33 = q;
        pm._34 = 1.0f;
        pm._43 = -zf * q;
        proj = XMLoadFloat4x4(&pm);
    } else {
        proj = XMMatrixPerspectiveFovLH(XMConvertToRadians(fovYDeg), aspect, zf, zn);
    }

    // yaw right -> rotate around world up (-yaw), scene shifts left
    // pitch up -> rotate x (+pitch), scene shifts down
    // keeping camerapitchuprad in both views keeps yaw around world up
    const float targetPitchRad = std::max(-kMaxPitchRad,
                                          std::min(kMaxPitchRad, cameraPitchUpRad + XMConvertToRadians(pitchUpDeg)));
    const XMMATRIX renderedView = (fabsf(cameraPitchUpRad) > 1e-5f)
                                      ? XMMatrixRotationX(cameraPitchUpRad)
                                      : XMMatrixIdentity();
    // the camera turns around a pivot at the hero, which keeps its place in view space. world space here is centred on the rendered
    // camera: move the pivot into the origin, turn, and put it back to where the camera always sees it.
    const XMVECTOR pivotInView = XMVectorSet(-orbitRight, 0.0f, orbitBack, 0.0f);
    const XMVECTOR pivotInWorld = XMVector3TransformNormal(pivotInView, XMMatrixTranspose(renderedView));
    const XMMATRIX targetView = XMMatrixTranslationFromVector(XMVectorNegate(pivotInWorld)) *
                                XMMatrixRotationY(XMConvertToRadians(-yawRightDeg)) * XMMatrixRotationX(targetPitchRad) *
                                XMMatrixTranslationFromVector(pivotInView);

    XMStoreFloat4x4(reinterpret_cast<XMFLOAT4X4*>(outTargetView), targetView);
    XMStoreFloat4x4(reinterpret_cast<XMFLOAT4X4*>(outRenderedView), renderedView);
    XMStoreFloat4x4(reinterpret_cast<XMFLOAT4X4*>(outProj), proj);
}

bool LatewarpDX11::init(ID3D11Device* device, IDXGIAdapter* adapter, const std::wstring& searchDir) {
    if (ready_) return true;
    if (!device || !adapter) {
        telem_.status = "Invalid D3D11 device/adapter";
        return false;
    }
    device_ = device;

    std::wstring featureDir = locateLatewarpDir(searchDir);
    if (featureDir.empty()) {
        telem_.status = "nvngx_latewarp.dll not found";
        return false;
    }
    telem_.runtimePath = toUtf8((fs::path(featureDir) / L"nvngx_latewarp.dll").wstring());

    std::wstring logDir = (fs::path(searchDir.empty() ? featureDir : searchDir) / L"ngx_logs").wstring();
    std::error_code ec;
    fs::create_directories(logDir, ec);

    std::wstring exeDir;
    wchar_t exePath[MAX_PATH]{};
    if (GetModuleFileNameW(nullptr, exePath, MAX_PATH)) {
        exeDir = fs::path(exePath).parent_path().wstring();
    }
    const wchar_t* paths[2] = { featureDir.c_str(), exeDir.empty() ? featureDir.c_str() : exeDir.c_str() };
    NVSDK_NGX_FeatureCommonInfo common{};
    common.PathListInfo.Path = paths;
    common.PathListInfo.Length = (!exeDir.empty() && exeDir != featureDir) ? 2u : 1u;
    common.LoggingInfo.MinimumLoggingLevel = NVSDK_NGX_LOGGING_LEVEL_ON;

    unsigned long long activeAppId = kDeadlockAppId;
    NVSDK_NGX_Result r = NVSDK_NGX_D3D11_Init(activeAppId, logDir.c_str(), device_, &common, NVSDK_NGX_Version_API);
    if (!NVSDK_NGX_SUCCEED(r)) {
        activeAppId = kFallbackAppId;
        r = NVSDK_NGX_D3D11_Init(activeAppId, logDir.c_str(), device_, &common, NVSDK_NGX_Version_API);
    }
    if (!NVSDK_NGX_SUCCEED(r)) {
        char buf[160];
        snprintf(buf, sizeof(buf), "NGX D3D11 Init failed: 0x%08X", (unsigned)r);
        telem_.status = buf;
        return false;
    }
    ngxInitialized_ = true;

    NVSDK_NGX_FeatureDiscoveryInfo info{};
    info.SDKVersion = NVSDK_NGX_Version_API;
    info.FeatureID = kLatewarpFeat;
    info.Identifier.IdentifierType = NVSDK_NGX_Application_Identifier_Type_Application_Id;
    info.Identifier.v.ApplicationId = activeAppId;
    info.ApplicationDataPath = logDir.c_str();
    info.FeatureInfo = &common;

    NVSDK_NGX_FeatureRequirement req{};
    r = NVSDK_NGX_D3D11_GetFeatureRequirements(adapter, &info, &req);
    if (!NVSDK_NGX_SUCCEED(r) || req.FeatureSupported != 0) {
        char buf[220];
        if ((uint32_t)r == 0xBAD00012u) {
            snprintf(buf, sizeof(buf),
                     "Late --attach blocked by NGX path cache (0xBAD00012) - launch via Launch_Deadlock_Reflex2.cmd");
        } else {
            snprintf(buf, sizeof(buf), "Reflex 2 unsupported (res=0x%08X bits=0x%X)", (unsigned)r, (unsigned)req.FeatureSupported);
        }
        telem_.status = buf;
        return false;
    }

    r = NVSDK_NGX_D3D11_AllocateParameters(&params_);
    if (!NVSDK_NGX_SUCCEED(r) || !params_) {
        telem_.status = "NGX AllocateParameters failed";
        return false;
    }

    // create timestamp queries for non-blocking gpu profiling
    for (int i = 0; i < kTimerSlots; ++i) {
        D3D11_QUERY_DESC qd{};
        qd.Query = D3D11_QUERY_TIMESTAMP_DISJOINT;
        device_->CreateQuery(&qd, &qDisjoint_[i]);
        qd.Query = D3D11_QUERY_TIMESTAMP;
        device_->CreateQuery(&qd, &qStart_[i]);
        device_->CreateQuery(&qd, &qEnd_[i]);
        qInFlight_[i] = false;
    }

    initShaders();

    ready_ = true;
    telem_.ready = true;
    telem_.status = "Ready (NVIDIA nvngx_latewarp.dll, D3D11)";
    return true;
}

bool LatewarpDX11::compileShader(const char* source, const char* define, ComPtr<ID3D11ComputeShader>& shader) {
    const D3D_SHADER_MACRO macros[] = { { define, "1" }, { nullptr, nullptr } };
    ComPtr<ID3DBlob> code, errors;
    return SUCCEEDED(D3DCompile(source, strlen(source), define, macros, nullptr, "main", "cs_5_0", D3DCOMPILE_OPTIMIZATION_LEVEL3, 0, &code, &errors)) &&
           SUCCEEDED(device_->CreateComputeShader(code->GetBufferPointer(), code->GetBufferSize(), nullptr, &shader));
}

// without these shaders the warp still works, only without the near mask and with doubled edges around the hero
void LatewarpDX11::initShaders() {
    D3D11_BUFFER_DESC bd{};
    bd.Usage = D3D11_USAGE_DYNAMIC;
    bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    bd.ByteWidth = sizeof(NearMaskCB);
    device_->CreateBuffer(&bd, nullptr, &maskCB_);
    bd.ByteWidth = sizeof(OrbitEdgesCB);
    device_->CreateBuffer(&bd, nullptr, &edgesCB_);
    D3D11_SAMPLER_DESC sd{};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    device_->CreateSamplerState(&sd, &pointSampler_);
    compileShader(kNearMaskHLSL, "NEAR_MASK", maskCS_);
    compileShader(kOrbitEdgesHLSL, "MEASURE", measureCS_);
    compileShader(kOrbitEdgesHLSL, "SELECT", selectCS_);
    compileShader(kOrbitEdgesHLSL, "MEND", mendCS_);
}

bool LatewarpDX11::ensureResources(ID3D11DeviceContext* ctx, uint32_t w, uint32_t h,
                                   DXGI_FORMAT colorFmt, DXGI_FORMAT depthFmt) {
    DXGI_FORMAT typedColor = typedColorFormat(colorFmt);
    if (typedColor == DXGI_FORMAT_UNKNOWN) {
        char buf[96];
        snprintf(buf, sizeof(buf), "Unsupported color fmt %u", (unsigned)colorFmt);
        telem_.status = buf;
        return false;
    }
    if (feature_ && width_ == w && height_ == h && colorFmt_ == typedColor && depthFmt_ == depthFmt) {
        return true;
    }

    releaseSwapchainResources();

    D3D11_TEXTURE2D_DESC odesc{};
    odesc.Width = w;
    odesc.Height = h;
    odesc.MipLevels = 1;
    odesc.ArraySize = 1;
    odesc.Format = typedColor;
    odesc.SampleDesc.Count = 1;
    odesc.Usage = D3D11_USAGE_DEFAULT;
    odesc.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device_->CreateTexture2D(&odesc, nullptr, &warpOutput_))) return false;

    device_->CreateUnorderedAccessView(warpOutput_.Get(), nullptr, &outputUav_);
    createShaderTexture(w, h, DXGI_FORMAT_R8_UNORM, noWarpMask_);
    createShaderTexture((w + 7) / 8, (h + 7) / 8, DXGI_FORMAT_R32G32_FLOAT, edges_);
    createShaderBuffer(((w + 7) / 8) * ((h + 7) / 8) * 2, 0, tiles_);
    createShaderBuffer(4, D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS, tileArguments_);

    params_->Set("Latewarp.Output.Width", w);
    params_->Set("Latewarp.Output.Height", h);
    NVSDK_NGX_Result r = NVSDK_NGX_D3D11_CreateFeature(ctx, kLatewarpFeat, params_, &feature_);
    if (!NVSDK_NGX_SUCCEED(r) || !feature_) {
        char buf[128];
        snprintf(buf, sizeof(buf), "CreateFeature(%ux%u) failed: 0x%08X", w, h, (unsigned)r);
        telem_.status = buf;
        feature_ = nullptr;
        return false;
    }

    width_ = w;
    height_ = h;
    colorFmt_ = typedColor;
    depthFmt_ = depthFmt;
    telem_.width = w;
    telem_.height = h;
    telem_.status = "Active (NVIDIA Reflex 2 Frame Warp)";
    setConstantParameters();
    return true;
}

// the dll reads this table on every evaluation. only what differs from frame to frame is set in warpprehud().
void LatewarpDX11::setConstantParameters() {
    params_->Set("Latewarp.Backbuffer", (ID3D11Resource*)nullptr);
    params_->Set("Latewarp.UIColorAlpha", (ID3D11Resource*)nullptr);
    params_->Set("MotionVectors", (ID3D11Resource*)nullptr);
    params_->Set("Output", (ID3D11Resource*)warpOutput_.Get());
    for (const char* key : { "Latewarp.HudlessColor", "Latewarp.Depth", "Latewarp.Output", "Latewarp.NoWarpMask" }) {
        setSubrect(params_, key, width_, height_);
    }

    params_->Set("Latewarp.MatrixBuffer", (void*)nullptr);
    params_->Set("Latewarp.WorldToViewMatrix", (void*)targetView_);
    params_->Set("Latewarp.ViewToClipMatrix", (void*)proj_);
    params_->Set("Latewarp.PrevRenderedWorldToViewMatrix", (void*)renderedView_);
    params_->Set("Latewarp.PrevRenderedViewToClipMatrix", (void*)proj_);

    params_->Set("Latewarp.EvalFlags", 0u);
    params_->Set("Latewarp.UsePremultiplyUIAlpha", 0u);
    params_->Set("Latewarp.IsRenderedFrame", 0u);
}

// stand-in for a texture of the game that shaders cannot read
bool LatewarpDX11::ensureCopy(DXGI_FORMAT format, ComPtr<ID3D11Texture2D>& copy) {
    if (copy) return true;
    D3D11_TEXTURE2D_DESC d{};
    d.Width = width_;
    d.Height = height_;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = format;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    return SUCCEEDED(device_->CreateTexture2D(&d, nullptr, &copy));
}

void LatewarpDX11::createShaderTexture(uint32_t w, uint32_t h, DXGI_FORMAT format, ShaderTexture& t) {
    D3D11_TEXTURE2D_DESC d{};
    d.Width = w;
    d.Height = h;
    d.MipLevels = 1;
    d.ArraySize = 1;
    d.Format = format;
    d.SampleDesc.Count = 1;
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(device_->CreateTexture2D(&d, nullptr, &t.texture))) return;
    device_->CreateShaderResourceView(t.texture.Get(), nullptr, &t.srv);
    device_->CreateUnorderedAccessView(t.texture.Get(), nullptr, &t.uav);
}

void LatewarpDX11::createShaderBuffer(uint32_t count, UINT misc, ShaderBuffer& b) {
    D3D11_BUFFER_DESC d{};
    d.ByteWidth = count * sizeof(uint32_t);
    d.Usage = D3D11_USAGE_DEFAULT;
    d.BindFlags = D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_SHADER_RESOURCE;
    d.MiscFlags = misc;
    if (FAILED(device_->CreateBuffer(&d, nullptr, &b.buffer))) return;
    D3D11_SHADER_RESOURCE_VIEW_DESC sd{};
    sd.Format = DXGI_FORMAT_R32_UINT;
    sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFER;
    sd.Buffer.NumElements = count;
    device_->CreateShaderResourceView(b.buffer.Get(), &sd, &b.srv);
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud{};
    ud.Format = DXGI_FORMAT_R32_UINT;
    ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    ud.Buffer.NumElements = count;
    device_->CreateUnorderedAccessView(b.buffer.Get(), &ud, &b.uav);
}

// view of a texture of the game, made again only when the game uses another texture than in the last frame
ID3D11ShaderResourceView* LatewarpDX11::viewOf(ID3D11Texture2D* texture, DXGI_FORMAT format, GameTextureView& cached) {
    if (cached.texture != texture) {
        cached.srv.Reset();
        cached.texture = texture;
        D3D11_SHADER_RESOURCE_VIEW_DESC d{};
        d.Format = format;
        d.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
        d.Texture2D.MipLevels = 1;
        if (format != DXGI_FORMAT_UNKNOWN) device_->CreateShaderResourceView(texture, &d, &cached.srv);
    }
    return cached.srv.Get();
}

// runs a shader. false (and nothing done) if something it needs could not be created.
bool LatewarpDX11::runShader(ID3D11DeviceContext* ctx, ID3D11ComputeShader* shader, ID3D11Buffer* constants,
                             std::initializer_list<ID3D11ShaderResourceView*> inputs, std::initializer_list<ID3D11UnorderedAccessView*> outputs,
                             uint32_t threadsX, uint32_t threadsY, ID3D11Buffer* groupCounts) {
    auto missing = [](const auto& list) { return std::find(list.begin(), list.end(), nullptr) != list.end(); };
    if (!shader || !constants || !pointSampler_ || missing(inputs) || missing(outputs)) return false;
    ID3D11UnorderedAccessView* const noOutputs[2]{};
    ID3D11ShaderResourceView* const noInputs[3]{};
    ctx->CSSetShader(shader, nullptr, 0);
    ctx->CSSetConstantBuffers(0, 1, &constants);
    ctx->CSSetSamplers(0, 1, pointSampler_.GetAddressOf());
    ctx->CSSetUnorderedAccessViews(0, (UINT)outputs.size(), outputs.begin(), nullptr);
    ctx->CSSetShaderResources(0, (UINT)inputs.size(), inputs.begin());
    if (groupCounts) ctx->DispatchIndirect(groupCounts, 0);
    else ctx->Dispatch((threadsX + 7) / 8, (threadsY + 7) / 8, 1);
    ctx->CSSetUnorderedAccessViews(0, (UINT)outputs.size(), noOutputs, nullptr);
    ctx->CSSetShaderResources(0, (UINT)inputs.size(), noInputs);
    return true;
}

template <typename T>
static bool upload(ID3D11DeviceContext* ctx, ID3D11Buffer* buffer, const T& data) {
    D3D11_MAPPED_SUBRESOURCE map{};
    if (!buffer || FAILED(ctx->Map(buffer, 0, D3D11_MAP_WRITE_DISCARD, 0, &map))) return false;
    memcpy(map.pData, &data, sizeof(data));
    ctx->Unmap(buffer, 0);
    return true;
}

bool LatewarpDX11::dispatchNearMask(ID3D11DeviceContext* ctx, ID3D11Texture2D* depth, float threshold) {
    return upload(ctx, maskCB_.Get(), NearMaskCB{ threshold, width_, height_, 0.0f }) &&
           runShader(ctx, maskCS_.Get(), maskCB_.Get(), { viewOf(depth, depthSrvFormat(depthFmt_), depthView_) }, { noWarpMask_.uav.Get() }, width_, height_);
}

// repairs the edges around the hero in the warped picture (see korbitedgeshlsl)
void LatewarpDX11::mendOrbitEdges(ID3D11DeviceContext* ctx, ID3D11Texture2D* color, ID3D11Texture2D* depth, const WarpRequest& req) {
    if (req.orbitBack < 1.0f || !req.depthInverted) return;
    const XMMATRIX target = XMLoadFloat4x4(reinterpret_cast<const XMFLOAT4X4*>(targetView_));
    const XMMATRIX rendered = XMLoadFloat4x4(reinterpret_cast<const XMFLOAT4X4*>(renderedView_));
    OrbitEdgesCB cb{};
    XMStoreFloat4x4(&cb.toRendered, XMMatrixInverse(nullptr, target) * rendered);
    cb.projection[0] = proj_[0];
    cb.projection[1] = proj_[5];
    cb.size[0] = (float)width_;
    cb.size[1] = (float)height_;
    cb.nearest = 1.6f / req.orbitBack; // the hero's back and hair are nearer than the hero's middle
    cb.zNear = req.zNear;
    const float moved = std::hypot(cb.toRendered._41, cb.toRendered._42, cb.toRendered._43);
    const float apart = moved * cb.nearest * 0.5f * std::max(proj_[0] * cb.size[0], proj_[5] * cb.size[1]);
    if (!(apart > 0.5f) || !tileArguments_.buffer || !upload(ctx, edgesCB_.Get(), cb)) return; // less than half a pixel cannot be seen

    ID3D11ShaderResourceView* const depthSrv = viewOf(depth, depthSrvFormat(depthFmt_), depthView_);
    const uint32_t tilesX = (width_ + 7) / 8, tilesY = (height_ + 7) / 8, noTiles[4] = { 0, 1, 1, 0 };
    ctx->UpdateSubresource(tileArguments_.buffer.Get(), 0, nullptr, noTiles, 0, 0);
    if (runShader(ctx, measureCS_.Get(), edgesCB_.Get(), { depthSrv }, { edges_.uav.Get() }, tilesX, tilesY) &&
        runShader(ctx, selectCS_.Get(), edgesCB_.Get(), { edges_.srv.Get() }, { tiles_.uav.Get(), tileArguments_.uav.Get() }, tilesX, tilesY)) {
        runShader(ctx, mendCS_.Get(), edgesCB_.Get(), { tiles_.srv.Get(), depthSrv, viewOf(color, colorFmt_, colorView_) }, { outputUav_.Get() },
                  0, 0, tileArguments_.buffer.Get());
    }
}

void LatewarpDX11::pollGpuTiming(ID3D11DeviceContext* ctx) {
    int readIdx = (qWriteIdx_ + 1) % kTimerSlots;
    if (!qInFlight_[readIdx] || !qDisjoint_[readIdx]) return;
    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT disj{};
    if (ctx->GetData(qDisjoint_[readIdx].Get(), &disj, sizeof(disj), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
        return;
    UINT64 ts0 = 0, ts1 = 0;
    if (ctx->GetData(qStart_[readIdx].Get(), &ts0, sizeof(ts0), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
        return;
    if (ctx->GetData(qEnd_[readIdx].Get(), &ts1, sizeof(ts1), D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK)
        return;
    qInFlight_[readIdx] = false;
    if (!disj.Disjoint && disj.Frequency > 0 && ts1 >= ts0) {
        float ms = (float)((double)(ts1 - ts0) * 1000.0 / (double)disj.Frequency);
        telem_.lastGpuMs = ms;
        telem_.avgGpuMs = (telem_.avgGpuMs <= 0.0001f) ? ms : (telem_.avgGpuMs * 0.92f + ms * 0.08f);
    }
}

bool LatewarpDX11::warpPreHud(ID3D11DeviceContext* ctx, const WarpRequest& req) {
    if (!ready_ || !ctx || !req.srcColorRT || !req.srcDepth) return false;

    // skip when camera didn't move
    if (fabsf(req.yawRightDeg) < 1e-4f && fabsf(req.pitchUpDeg) < 1e-4f) {
        pollGpuTiming(ctx);
        telem_.totalSkips++;
        return true;
    }

    D3D11_TEXTURE2D_DESC cd{}, dd{};
    req.srcColorRT->GetDesc(&cd);
    req.srcDepth->GetDesc(&dd);
    if (cd.Width == 0 || cd.Height == 0 || cd.Width != dd.Width || cd.Height != dd.Height ||
        cd.SampleDesc.Count != 1 || dd.SampleDesc.Count != 1) {
        return false;
    }

    D3D11StateGuard guard(ctx);

    if (!ensureResources(ctx, cd.Width, cd.Height, cd.Format, dd.Format)) {
        return false;
    }

    // deadlock's own textures are used as they are where shaders can read them. an srgb colour target is copied, because the dll
    // would convert its values.
    const bool readColor = (cd.BindFlags & D3D11_BIND_SHADER_RESOURCE) &&
                           (cd.Format == colorFmt_ || cd.Format == DXGI_FORMAT_R8G8B8A8_TYPELESS);
    const bool readDepth = (dd.BindFlags & D3D11_BIND_SHADER_RESOURCE) != 0;
    if (!readColor && !ensureCopy(colorFmt_, colorCopy_)) return false;
    if (!readDepth && !ensureCopy(depthFmt_, depthCopy_)) return false;
    ID3D11Texture2D* const color = readColor ? req.srcColorRT : colorCopy_.Get();
    ID3D11Texture2D* const depth = readDepth ? req.srcDepth : depthCopy_.Get();
    telem_.inputsCopied = !readColor || !readDepth;

    pollGpuTiming(ctx);

    const bool doTime = (qDisjoint_[qWriteIdx_] && !qInFlight_[qWriteIdx_]);
    if (doTime) {
        ctx->Begin(qDisjoint_[qWriteIdx_].Get());
        ctx->End(qStart_[qWriteIdx_].Get());
    }

    if (!readColor) ctx->CopyResource(color, req.srcColorRT);
    if (!readDepth) ctx->CopyResource(depth, req.srcDepth);

    const bool masked = req.nearMaskEnabled && dispatchNearMask(ctx, depth, req.nearMaskDepth);

    buildWarpMatrices(req.yawRightDeg, req.pitchUpDeg, req.fovYDeg, req.aspect,
                      req.customP00, req.customP11, targetView_, renderedView_, proj_,
                      req.zNear, req.cameraPitchUpRad, req.orbitBack, req.orbitRight);

    params_->Set("Latewarp.HudlessColor", (ID3D11Resource*)color);
    params_->Set("Depth", (ID3D11Resource*)depth);
    params_->Set("Latewarp.NoWarpMask", (ID3D11Resource*)(masked ? noWarpMask_.texture.Get() : nullptr));
    params_->Set("Latewarp.DepthInverted", req.depthInverted ? 1u : 0u);
    params_->Set("Latewarp.FrameID", ++frameId_);

    NVSDK_NGX_Result r = NVSDK_NGX_D3D11_EvaluateFeature(ctx, feature_, params_, nullptr);
    if (NVSDK_NGX_SUCCEED(r)) {
        if (!masked) mendOrbitEdges(ctx, color, depth, req);
        // copy warped scene back before hud draws
        ctx->CopyResource(req.srcColorRT, warpOutput_.Get());
        telem_.totalWarps++;
    } else {
        char buf[128];
        snprintf(buf, sizeof(buf), "EvaluateFeature failed: 0x%08X", (unsigned)r);
        telem_.status = buf;
    }

    if (doTime) {
        ctx->End(qEnd_[qWriteIdx_].Get());
        ctx->End(qDisjoint_[qWriteIdx_].Get());
        qInFlight_[qWriteIdx_] = true;
        qWriteIdx_ = (qWriteIdx_ + 1) % kTimerSlots;
    }

    return NVSDK_NGX_SUCCEED(r);
}

void LatewarpDX11::releaseSwapchainResources() {
    if (feature_) {
        NVSDK_NGX_D3D11_ReleaseFeature(feature_);
        feature_ = nullptr;
    }
    colorCopy_.Reset();
    depthCopy_.Reset();
    warpOutput_.Reset();
    outputUav_.Reset();
    noWarpMask_ = {};
    tiles_ = {};
    tileArguments_ = {};
    edges_ = {};
    depthView_ = {};
    colorView_ = {};
    width_ = 0;
    height_ = 0;
    colorFmt_ = DXGI_FORMAT_UNKNOWN;
    depthFmt_ = DXGI_FORMAT_UNKNOWN;
    for (int i = 0; i < kTimerSlots; ++i) qInFlight_[i] = false;
}

void LatewarpDX11::shutdown() {
    releaseSwapchainResources();
    maskCS_.Reset();
    measureCS_.Reset();
    selectCS_.Reset();
    mendCS_.Reset();
    maskCB_.Reset();
    edgesCB_.Reset();
    pointSampler_.Reset();
    for (int i = 0; i < kTimerSlots; ++i) {
        qDisjoint_[i].Reset();
        qStart_[i].Reset();
        qEnd_[i].Reset();
    }
    if (params_) {
        NVSDK_NGX_D3D11_DestroyParameters(params_);
        params_ = nullptr;
    }
    if (ngxInitialized_ && device_) {
        NVSDK_NGX_D3D11_Shutdown1(device_);
        ngxInitialized_ = false;
    }
    device_ = nullptr;
    ready_ = false;
    telem_.ready = false;
}
