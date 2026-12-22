#include "verify_harness.h"
#include "d3d11_state_guard.h"
#include "config.h"
#include "context_hooks.h"
#include "d3d11_hooks.h"
#include "ui_overlay.h"

#include <d3d11_1.h>
#include <d3dcompiler.h>
#include <wrl/client.h>
#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <string>
#include <vector>

using Microsoft::WRL::ComPtr;
namespace fs = std::filesystem;

namespace verify {
namespace {

constexpr int kNoHandoffTimeoutFrames = 600;
constexpr size_t kTimelineCapacity = 400000;

bool g_enabled = false;
fs::path g_dir;
ID3D11Device* g_dev = nullptr;         // non-owning
ID3D11DeviceContext* g_ctx = nullptr;  // non-owning
thread_local bool t_inModCode = false;

std::deque<std::string> g_queue;
bool g_scriptRunning = false;
int g_waitFrames = 0;
std::string g_captureName;
std::string g_prehudName;
int g_prehudFramesLeft = 0;
bool g_hudOnly = false;
std::string g_cbDumpName;
int g_gpuLoad = 0;

struct TimelineRow {
    uint32_t kind, sub, tid;
    int64_t qpc;
    uint64_t id;
    int64_t x, y;
    double a, b, c, d;
};
std::vector<TimelineRow> g_rows;
std::atomic<size_t> g_rowCount{0};
std::atomic<bool> g_timelineOn{false};
std::string g_timelineName;
int g_timelineFramesLeft = 0;

// nvapi_d3d_getlatency reports the last 64 frames (layout: nv_latency_result_params of the public nvapi, version 1)
struct LatencyFrame {
    uint64_t frameId, inputSample, simStart, simEnd, renderSubmitStart, renderSubmitEnd, presentStart, presentEnd;
    uint64_t driverStart, driverEnd, osQueueStart, osQueueEnd, gpuStart, gpuEnd;
    uint32_t gpuActiveUs, gpuFrameUs;
    uint8_t  reserved[120];
};
struct LatencyReport {
    uint32_t     version;
    LatencyFrame frames[64];
    uint8_t      reserved[32];
};
std::map<uint64_t, LatencyFrame> g_latency;
std::string g_latencyName;
int g_latencyFramesLeft = 0;

std::atomic<bool> g_traceOn{false};
std::string g_traceName;
std::string g_traceText;
std::map<const void*, int> g_traceIds;
struct DrawTally {
    int count[5]{}; // indexed by drawkind
    std::string firstSrvs;
    bool any() const { return std::any_of(std::begin(count), std::end(count), [](int n) { return n > 0; }); }
};
DrawTally g_tally;

int64_t qpcNow() {
    LARGE_INTEGER n{};
    QueryPerformanceCounter(&n);
    return n.QuadPart;
}

std::string describeResource(ID3D11Resource* res) {
    if (!res) return "-";
    ComPtr<ID3D11Texture2D> tex;
    char buf[128];
    if (SUCCEEDED(res->QueryInterface(IID_PPV_ARGS(&tex)))) {
        D3D11_TEXTURE2D_DESC d{};
        tex->GetDesc(&d);
        auto [it, fresh] = g_traceIds.try_emplace(tex.Get(), (int)g_traceIds.size() + 1);
        (void)fresh;
        snprintf(buf, sizeof(buf), "T%d(%ux%u fmt%u)", it->second, d.Width, d.Height, (unsigned)d.Format);
        return buf;
    }
    return "buffer/other";
}

template <class View>
std::string describeView(View* v) {
    if (!v) return "-";
    ComPtr<ID3D11Resource> r;
    v->GetResource(&r);
    return describeResource(r.Get());
}

void traceLine(const std::string& s) {
    g_traceText += s;
    g_traceText += '\n';
}

void flushTally() {
    if (!g_tally.any()) return;
    char buf[160];
    snprintf(buf, sizeof(buf), "      draws: indexed=%d draw=%d indexedInst=%d inst=%d indirect=%d  firstPS-SRVs: ",
             g_tally.count[0], g_tally.count[1], g_tally.count[2], g_tally.count[3], g_tally.count[4]);
    traceLine(buf + g_tally.firstSrvs);
    g_tally = DrawTally{};
}

bool shouldTrace(ID3D11DeviceContext* ctx) {
    return g_traceOn.load(std::memory_order_relaxed) && ctx == g_ctx && !t_inModCode;
}

void onDrawIndexedIndirect(ID3D11DeviceContext* c, ID3D11Buffer*, UINT) { if (shouldTrace(c)) traceDraw(c, DrawKind::Indirect); }
void onDrawInstancedIndirect(ID3D11DeviceContext* c, ID3D11Buffer*, UINT) { if (shouldTrace(c)) traceDraw(c, DrawKind::Indirect); }
void onDispatch(ID3D11DeviceContext* c, UINT x, UINT y, UINT z) {
    if (shouldTrace(c)) traceNote("Dispatch(%u,%u,%u)", x, y, z);
}
void onClearRtv(ID3D11DeviceContext* c, ID3D11RenderTargetView* v, const FLOAT* col) {
    if (shouldTrace(c)) traceNote("ClearRTV %s (%.2f %.2f %.2f %.2f)", describeView(v).c_str(), col[0], col[1], col[2], col[3]);
}
void onSetRtAndUav(ID3D11DeviceContext* c, UINT n, ID3D11RenderTargetView* const* r, ID3D11DepthStencilView* d,
                   UINT, UINT un, ID3D11UnorderedAccessView* const*, const UINT*) {
    if (!shouldTrace(c)) return;
    const bool hasRt = n != D3D11_KEEP_RENDER_TARGETS_AND_DEPTH_STENCIL && n > 0 && r;
    traceNote("OMSetRTandUAV rt=%u uav=%u rt0=%s ds=%s", n, un, hasRt ? describeView(r[0]).c_str() : "-", describeView(d).c_str());
}

ComPtr<ID3D11Texture2D> readbackCopy(ID3D11DeviceContext* ctx, ID3D11Texture2D* src, D3D11_TEXTURE2D_DESC& d) {
    src->GetDesc(&d);
    D3D11_TEXTURE2D_DESC sd = d;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.BindFlags = 0;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    sd.MiscFlags = 0;
    ComPtr<ID3D11Texture2D> stg;
    if (FAILED(g_dev->CreateTexture2D(&sd, nullptr, &stg))) return nullptr;
    ctx->CopyResource(stg.Get(), src);
    return stg;
}

// raw dump: "r2tx", width, height, dxgi format, then width * height 4-byte texels.
void dumpRaw(ID3D11DeviceContext* ctx, ID3D11Texture2D* src, const std::string& name) {
    D3D11_TEXTURE2D_DESC d{};
    ComPtr<ID3D11Texture2D> stg = readbackCopy(ctx, src, d);
    D3D11_MAPPED_SUBRESOURCE map{};
    if (!stg || FAILED(ctx->Map(stg.Get(), 0, D3D11_MAP_READ, 0, &map))) {
        modLog("[VERIFY] raw dump %s failed", name.c_str());
        return;
    }
    std::ofstream f(g_dir / (name + ".r2tx"), std::ios::binary);
    const uint32_t hdr[4] = { 0x58543252u, d.Width, d.Height, (uint32_t)d.Format };
    f.write(reinterpret_cast<const char*>(hdr), sizeof(hdr));
    for (UINT y = 0; y < d.Height; ++y)
        f.write(static_cast<const char*>(map.pData) + (size_t)y * map.RowPitch, (std::streamsize)d.Width * 4);
    ctx->Unmap(stg.Get(), 0);
}

void saveBackbufferBmp(IDXGISwapChain* sc, const std::string& name) {
    ComPtr<ID3D11Texture2D> bb;
    if (FAILED(sc->GetBuffer(0, IID_PPV_ARGS(&bb)))) return;
    D3D11_TEXTURE2D_DESC d{};
    ComPtr<ID3D11Texture2D> stg = readbackCopy(g_ctx, bb.Get(), d);
    D3D11_MAPPED_SUBRESOURCE map{};
    if (!stg || FAILED(g_ctx->Map(stg.Get(), 0, D3D11_MAP_READ, 0, &map))) {
        modLog("[VERIFY] backbuffer capture %s failed", name.c_str());
        return;
    }
    const bool bgra = (d.Format == DXGI_FORMAT_B8G8R8A8_UNORM || d.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
                       d.Format == DXGI_FORMAT_B8G8R8A8_TYPELESS);
    const uint32_t rowBytes = (d.Width * 3 + 3) & ~3u;
    BITMAPFILEHEADER fh{};
    BITMAPINFOHEADER ih{};
    fh.bfType = 0x4D42;
    fh.bfOffBits = sizeof(fh) + sizeof(ih);
    fh.bfSize = fh.bfOffBits + rowBytes * d.Height;
    ih.biSize = sizeof(ih);
    ih.biWidth = (LONG)d.Width;
    ih.biHeight = -(LONG)d.Height;
    ih.biPlanes = 1;
    ih.biBitCount = 24;
    std::ofstream f(g_dir / (name + ".bmp"), std::ios::binary);
    f.write(reinterpret_cast<const char*>(&fh), sizeof(fh));
    f.write(reinterpret_cast<const char*>(&ih), sizeof(ih));
    std::vector<uint8_t> row(rowBytes, 0);
    for (UINT y = 0; y < d.Height; ++y) {
        const uint8_t* s = static_cast<const uint8_t*>(map.pData) + (size_t)y * map.RowPitch;
        for (UINT x = 0; x < d.Width; ++x) {
            row[x * 3 + 0] = s[x * 4 + (bgra ? 0 : 2)];
            row[x * 3 + 1] = s[x * 4 + 1];
            row[x * 3 + 2] = s[x * 4 + (bgra ? 2 : 0)];
        }
        f.write(reinterpret_cast<const char*>(row.data()), rowBytes);
    }
    g_ctx->Unmap(stg.Get(), 0);
    modLog("[VERIFY] saved %s.bmp", name.c_str());
}

void finishTrace() {
    flushTally();
    std::ofstream f(g_dir / (g_traceName + ".txt"), std::ios::binary);
    f << g_traceText;
    modLog("[VERIFY] saved trace %s.txt (%zu textures)", g_traceName.c_str(), g_traceIds.size());
    g_traceOn.store(false);
    g_traceName.clear();
    g_traceText.clear();
    g_traceIds.clear();
}

void finishTimeline() {
    g_timelineOn.store(false);
    const size_t n = std::min(g_rowCount.load(), g_rows.size());
    LARGE_INTEGER fq{};
    QueryPerformanceFrequency(&fq);
    FILE* f = nullptr;
    if (_wfopen_s(&f, (g_dir / (g_timelineName + ".csv")).c_str(), L"wb") == 0 && f) {
        fprintf(f, "kind,sub,tid,ms,id,x,y,a,b,c,d\n");
        const int64_t t0 = n ? g_rows[0].qpc : 0;
        for (size_t i = 0; i < n; ++i) {
            const TimelineRow& r = g_rows[i];
            fprintf(f, "%u,%u,%u,%.5f,%llu,%lld,%lld,%.9g,%.9g,%.9g,%.9g\n", r.kind, r.sub, r.tid,
                    (double)(r.qpc - t0) * 1000.0 / (double)fq.QuadPart, (unsigned long long)r.id,
                    (long long)r.x, (long long)r.y, r.a, r.b, r.c, r.d);
        }
        fclose(f);
    }
    modLog("[VERIFY] saved timeline %s.csv (%zu rows)", g_timelineName.c_str(), n);
    g_timelineName.clear();
}

void collectLatency() {
    if (g_latencyName.empty()) return;
    if (--g_latencyFramesLeft > 0 && g_latencyFramesLeft % 32 != 0) return;

    using QueryInterfaceFn = void*(__cdecl*)(unsigned int);
    using GetLatencyFn = int(__cdecl*)(IUnknown*, LatencyReport*);
    const HMODULE nvapi = GetModuleHandleW(L"nvapi64.dll");
    const auto query = nvapi ? reinterpret_cast<QueryInterfaceFn>(GetProcAddress(nvapi, "nvapi_QueryInterface")) : nullptr;
    const auto getLatency = query ? reinterpret_cast<GetLatencyFn>(query(0x1A587F9Cu)) : nullptr;
    static LatencyReport report;
    report = {};
    report.version = (uint32_t)sizeof(report) | (1u << 16);
    const int status = getLatency ? getLatency(g_dev, &report) : -1;
    if (status == 0) {
        for (const LatencyFrame& f : report.frames) if (f.frameId && f.gpuEnd) g_latency[f.frameId] = f;
    }
    if (g_latencyFramesLeft > 0) return;

    std::ofstream out(g_dir / (g_latencyName + ".csv"));
    out << "frame,inputSample,simStart,simEnd,renderSubmitStart,renderSubmitEnd,presentStart,presentEnd,driverStart,driverEnd,"
           "osQueueStart,osQueueEnd,gpuStart,gpuEnd,gpuActiveUs,gpuFrameUs\n";
    for (const auto& [id, f] : g_latency) {
        out << id;
        for (const uint64_t t : { f.inputSample, f.simStart, f.simEnd, f.renderSubmitStart, f.renderSubmitEnd, f.presentStart, f.presentEnd,
                                  f.driverStart, f.driverEnd, f.osQueueStart, f.osQueueEnd, f.gpuStart, f.gpuEnd }) out << ',' << t;
        out << ',' << f.gpuActiveUs << ',' << f.gpuFrameUs << '\n';
    }
    modLog("[VERIFY] saved latency report %s.csv (%zu frames, last NvAPI status %d)", g_latencyName.c_str(), g_latency.size(), status);
    g_latency.clear();
    g_latencyName.clear();
}

void runCommand(const std::string& line, ModConfig& cfg, UiOverlay& ui) {
    std::istringstream is(line);
    std::string cmd, arg;
    is >> cmd;
    if (cmd == "wait") is >> g_waitFrames;
    else if (cmd == "enabled") { int v = 1; is >> v; cfg.enabled = (v != 0); }
    else if (cmd == "yaw") is >> cfg.testYawDeg;
    else if (cmd == "pitch") is >> cfg.testPitchDeg;
    else if (cmd == "nearmask") { int v = 0; is >> v; cfg.nearMaskEnabled = (v != 0); }
    else if (cmd == "orbit") { int v = 1; is >> v; cfg.orbitEnabled = (v != 0); }
    else if (cmd == "lateread") { int v = 1; is >> v; cfg.lateMouseRead = (v != 0); }
    else if (cmd == "holdsim") { int v = 1; is >> v; cfg.holdSimulation = (v != 0); }
    else if (cmd == "gpuload") is >> g_gpuLoad;
    else if (cmd == "menu") { int v = 0; is >> v; ui.setMenuOpen(v != 0); }
    else if (cmd == "hudonly") { int v = 0; is >> v; g_hudOnly = (v != 0); }
    else if (cmd == "capture") is >> g_captureName;
    else if (cmd == "prehud") { is >> g_prehudName; g_prehudFramesLeft = kNoHandoffTimeoutFrames; }
    else if (cmd == "cbdump") is >> g_cbDumpName;
    else if (cmd == "trace") { is >> g_traceName; g_traceOn.store(true); }
    else if (cmd == "timeline") {
        is >> g_timelineFramesLeft >> g_timelineName;
        g_rows.resize(kTimelineCapacity);
        g_rowCount.store(0);
        g_timelineOn.store(true);
    } else if (cmd == "latency") is >> g_latencyFramesLeft >> g_latencyName;
    else if (cmd == "note") modLog("[VERIFY] %s", line.c_str() + 4);
    else if (!cmd.empty()) modLog("[VERIFY] unknown command: %s", line.c_str());
}

bool busy() {
    return g_waitFrames > 0 || !g_captureName.empty() || !g_prehudName.empty() || !g_cbDumpName.empty() ||
           g_traceOn.load() || g_timelineOn.load();
}

void pollCommandFile() {
    const fs::path cmdFile = g_dir / "cmd.txt";
    std::error_code ec;
    if (!fs::is_regular_file(cmdFile, ec)) return;
    std::vector<std::string> lines;
    {
        std::ifstream f(cmdFile);
        std::string line;
        while (std::getline(f, line)) {
            while (!line.empty() && (line.back() == '\r' || line.back() == ' ')) line.pop_back();
            if (!line.empty()) lines.push_back(line);
        }
    }
    if (lines.empty()) return; // still locked by the writer or a virus scanner: retry next frame, never drop it
    if (!fs::remove(cmdFile, ec) || ec) return;
    g_queue.assign(lines.begin(), lines.end());
    g_scriptRunning = true;
}

} // namespace

bool init() {
    wchar_t buf[MAX_PATH]{};
    const DWORD n = GetEnvironmentVariableW(L"REFLEX2_VERIFY_DIR", buf, MAX_PATH);
    if (n == 0 || n >= MAX_PATH) return false;
    g_dir = buf;
    std::error_code ec;
    fs::create_directories(g_dir, ec);
    g_enabled = true;
    return true;
}

bool enabled() { return g_enabled; }

void attach(ID3D11Device* device, ID3D11DeviceContext* immediateContext, const ContextFunctions& functions) {
    if (!g_enabled || !device || !immediateContext) return;
    g_dev = device;
    g_ctx = immediateContext;
    ContextHook<&onSetRtAndUav>::create(functions.at(34));
    ContextHook<&onDrawIndexedIndirect>::create(functions.at(39));
    ContextHook<&onDrawInstancedIndirect>::create(functions.at(40));
    ContextHook<&onDispatch>::create(functions.at(41));
    ContextHook<&onClearRtv>::create(functions.at(50));
}

bool timelineActive() { return g_timelineOn.load(std::memory_order_relaxed); }

void timeline(Ev kind, uint32_t sub, uint64_t id, int64_t x, int64_t y, double a, double b, double c, double d) {
    if (!timelineActive()) return;
    const size_t i = g_rowCount.fetch_add(1, std::memory_order_relaxed);
    if (i >= g_rows.size()) return;
    g_rows[i] = { (uint32_t)kind, sub, GetCurrentThreadId(), qpcNow(), id, x, y, a, b, c, d };
}

bool traceActive() { return g_traceOn.load(std::memory_order_relaxed) && !t_inModCode; }

void traceOMSetRT(UINT numViews, ID3D11RenderTargetView* const* rtvs, ID3D11DepthStencilView* dsv) {
    if (!traceActive()) return;
    flushTally();
    std::string s = "OMSetRT n=" + std::to_string(numViews) + " [";
    for (UINT i = 0; i < numViews && rtvs; ++i) s += describeView(rtvs[i]) + " ";
    traceLine(s + "] ds=" + describeView(dsv));
}

void traceClearDSV(ID3D11DepthStencilView* dsv, UINT flags, float depth) {
    if (!traceActive()) return;
    flushTally();
    traceNote("ClearDSV %s flags=%u depth=%.3f", describeView(dsv).c_str(), flags, depth);
}

void traceDraw(ID3D11DeviceContext* ctx, DrawKind kind) {
    if (!g_tally.any()) {
        ID3D11ShaderResourceView* srvs[6]{};
        ctx->PSGetShaderResources(0, 6, srvs);
        for (auto* s : srvs) {
            g_tally.firstSrvs += describeView(s) + " ";
            if (s) s->Release();
        }
    }
    g_tally.count[(int)kind]++;
}

void traceCopy(const char* call, ID3D11Resource* dst, ID3D11Resource* src) {
    const std::string d = describeResource(dst), s = describeResource(src);
    if (d == "buffer/other") return;
    flushTally();
    traceNote("%s %s <- %s", call, d.c_str(), s.c_str());
}

void traceNote(const char* fmt, ...) {
    if (!g_traceOn.load(std::memory_order_relaxed)) return;
    char buf[512];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    flushTally();
    traceLine(buf);
}

bool hudOnly() { return g_hudOnly; }

// one full-screen pass that calculates for a long time and adds black, so the picture stays the same
void addGpuLoad(ID3D11DeviceContext* ctx, ID3D11Texture2D* color) {
    if (g_gpuLoad <= 0) return;
    static ComPtr<ID3D11VertexShader> vs;
    static ComPtr<ID3D11PixelShader> ps;
    static ComPtr<ID3D11BlendState> addBlend;
    static ComPtr<ID3D11Buffer> rounds;
    if (!rounds) {
        static const char hlsl[] =
            "cbuffer Load : register(b0) { uint rounds; };"
            "float4 vs(uint i : SV_VertexID) : SV_Position { return float4(i == 2 ? 3 : -1, i == 1 ? 3 : -1, 0.5, 1); }"
            "float4 ps(float4 p : SV_Position) : SV_Target {"
            "    float a = p.x;"
            "    [loop] for (uint i = 0; i < rounds; ++i) a = sin(a) * 1.7 + cos(a * 0.3);"
            "    return a > 1e9 ? 1 : 0;"
            "}";
        ComPtr<ID3DBlob> vsCode, psCode;
        D3D11_BLEND_DESC blend{};
        blend.RenderTarget[0] = { TRUE, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD,
                                  D3D11_COLOR_WRITE_ENABLE_ALL };
        const D3D11_BUFFER_DESC constants{ 16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0 };
        if (FAILED(D3DCompile(hlsl, sizeof(hlsl) - 1, nullptr, nullptr, nullptr, "vs", "vs_5_0", 0, 0, &vsCode, nullptr)) ||
            FAILED(D3DCompile(hlsl, sizeof(hlsl) - 1, nullptr, nullptr, nullptr, "ps", "ps_5_0", 0, 0, &psCode, nullptr)) ||
            FAILED(g_dev->CreateVertexShader(vsCode->GetBufferPointer(), vsCode->GetBufferSize(), nullptr, &vs)) ||
            FAILED(g_dev->CreatePixelShader(psCode->GetBufferPointer(), psCode->GetBufferSize(), nullptr, &ps)) ||
            FAILED(g_dev->CreateBlendState(&blend, &addBlend)) || FAILED(g_dev->CreateBuffer(&constants, nullptr, &rounds))) {
            modLog("[VERIFY] gpuload is not available");
            g_gpuLoad = 0;
            return;
        }
    }
    D3D11_TEXTURE2D_DESC size{};
    color->GetDesc(&size);
    const D3D11_RENDER_TARGET_VIEW_DESC view{ .Format = DXGI_FORMAT_R8G8B8A8_UNORM, .ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D };
    ComPtr<ID3D11RenderTargetView> rtv;
    if (FAILED(g_dev->CreateRenderTargetView(color, &view, &rtv))) return;

    // not with swapdevicecontextstate: after an early flush the gpu then draws no pixels at all (seen with driver 621.47)
    const D3D11StateGuard gameState(ctx);
    ComPtr<ID3D11Buffer> gameConstants;
    ctx->PSGetConstantBuffers(0, 1, &gameConstants);
    const UINT constants[4]{ (UINT)g_gpuLoad };
    ctx->UpdateSubresource(rounds.Get(), 0, nullptr, constants, 0, 0);
    const D3D11_VIEWPORT whole{ 0, 0, (float)size.Width, (float)size.Height, 0, 1 };
    ctx->RSSetViewports(1, &whole);
    ctx->RSSetState(nullptr);
    ctx->OMSetDepthStencilState(nullptr, 0);
    ctx->IASetInputLayout(nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->VSSetShader(vs.Get(), nullptr, 0);
    ctx->PSSetShader(ps.Get(), nullptr, 0);
    ctx->PSSetConstantBuffers(0, 1, rounds.GetAddressOf());
    ctx->OMSetBlendState(addBlend.Get(), nullptr, 0xFFFFFFFF);
    ctx->OMSetRenderTargets(1, rtv.GetAddressOf(), nullptr);
    ctx->Draw(3, 0);
    ctx->PSSetConstantBuffers(0, 1, gameConstants.GetAddressOf());
}

void onHandoffBeforeWarp(ID3D11DeviceContext* ctx, ID3D11Texture2D* color, ID3D11Texture2D* depth) {
    if (g_prehudName.empty()) return;
    dumpRaw(ctx, color, g_prehudName + "_color");
    if (depth) dumpRaw(ctx, depth, g_prehudName + "_depth");
}

void onHandoffAfterWarp(ID3D11DeviceContext* ctx, ID3D11Texture2D* color) {
    if (g_prehudName.empty()) return;
    dumpRaw(ctx, color, g_prehudName + "_warped");
    modLog("[VERIFY] saved Pre-HUD dump %s", g_prehudName.c_str());
    g_prehudName.clear();
}

void onCameraCb(const float* f, int count) {
    if (g_cbDumpName.empty()) return;
    std::ofstream o(g_dir / (g_cbDumpName + ".txt"));
    for (int i = 0; i < count; ++i) o << i << ' ' << f[i] << '\n';
    modLog("[VERIFY] saved camera CB %s.txt (%d floats)", g_cbDumpName.c_str(), count);
    g_cbDumpName.clear();
}

void onPresentBegin(ModConfig& cfg, UiOverlay& ui) {
    if (!g_enabled) return;
    if (g_traceOn.load()) finishTrace();
    if (g_timelineOn.load() && --g_timelineFramesLeft <= 0) finishTimeline();
    collectLatency();
    if (!g_prehudName.empty() && --g_prehudFramesLeft <= 0) {
        modLog("[VERIFY] prehud %s: no handoff seen in %d frames", g_prehudName.c_str(), kNoHandoffTimeoutFrames);
        g_prehudName.clear();
    }
    if (g_waitFrames > 0) --g_waitFrames;
    if (!g_scriptRunning) pollCommandFile();
    while (!g_queue.empty() && !busy()) {
        const std::string line = g_queue.front();
        g_queue.pop_front();
        runCommand(line, cfg, ui);
    }
    if (g_scriptRunning && g_queue.empty() && !busy()) {
        g_scriptRunning = false;
        std::ofstream(g_dir / "done.txt") << "ok\n";
    }
}

void onPresentEnd(IDXGISwapChain* sc) {
    if (!g_enabled || g_captureName.empty()) return;
    saveBackbufferBmp(sc, g_captureName);
    g_captureName.clear();
}

ModCodeScope::ModCodeScope() : prev_(t_inModCode) { t_inModCode = true; }
ModCodeScope::~ModCodeScope() { t_inModCode = prev_; }

} // namespace verify
