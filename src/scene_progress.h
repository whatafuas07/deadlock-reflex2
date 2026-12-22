#pragma once
#include <algorithm>
#include <d3d11.h>
#include <wrl/client.h>

// observes when the gpu finishes the scenes, without waiting for it
struct SceneProgress {
    static constexpr int kSlots = 4;
    Microsoft::WRL::ComPtr<ID3D11Query> query[kSlots];
    double handoffMs[kSlots]{};
    double busyUntilMs = 0.0; // the last time the gpu was seen working on a scene
    int  oldest = 0;
    int  pending = 0;

    // everything recorded so far belongs to the scene of this frame
    void mark(ID3D11Device* dev, ID3D11DeviceContext* ctx, double nowMs) {
        if (pending == kSlots) return; // the gpu is that many frames behind: the marks it still has to reach are enough
        const int i = (oldest + pending) % kSlots;
        const D3D11_QUERY_DESC desc{ D3D11_QUERY_EVENT, 0 };
        if (!query[i] && FAILED(dev->CreateQuery(&desc, &query[i]))) return;
        ctx->End(query[i].Get());
        handoffMs[i] = nowMs;
        ++pending;
    }

    // calls onfinished(ms) for every scene the gpu has finished since the last time. ms = how long after its handoff the gpu was still seen
    // working on it. the time since then does not count: the render thread cannot look while it waits for the simulation, and taking that
    // for work of the gpu would make latemouseread wait for nothing (measured: 13% fewer frames in a crowded match).
    template <class OnFinished>
    void poll(ID3D11DeviceContext* ctx, double nowMs, OnFinished&& onFinished) {
        for (; pending > 0; --pending, oldest = (oldest + 1) % kSlots) {
            if (ctx->GetData(query[oldest].Get(), nullptr, 0, D3D11_ASYNC_GETDATA_DONOTFLUSH) != S_OK) {
                busyUntilMs = nowMs;
                return;
            }
            onFinished(std::max(0.0, busyUntilMs - handoffMs[oldest]));
        }
    }
};
