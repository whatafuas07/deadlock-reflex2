#pragma once
#include <MinHook.h>
#include <d3d11_4.h>
#include <wrl/client.h>
#include <algorithm>
#include <array>

// hooks for functions of the d3d11 immediate context.
//
// d3d11 exchanges the entries of the context's function table while a program runs. two sets of functions do the work, one
// of them with multithread protection. after a flush, or when the protection is switched, the table holds functions that
// forward the next call to the first set. hooking what the game's table contains at some moment is therefore a gamble:
// read right after a flush, it leaves nearly every later call unhooked. so both working sets are looked up and hooked.

constexpr int kContextFunctionSets = 2;
using ContextFunction = std::array<void*, kContextFunctionSets>;

class ContextFunctions {
public:
    // switches the context between its states, so it must be one that nothing else uses
    bool lookUp(ID3D11DeviceContext* unusedCtx) {
        using Microsoft::WRL::ComPtr;
        ComPtr<ID3D11Multithread> threading;
        if (!unusedCtx || FAILED(unusedCtx->QueryInterface(IID_PPV_ARGS(&threading)))) return false;
        ComPtr<ID3D11Device> device;
        ComPtr<ID3D11Query> query;
        unusedCtx->GetDevice(&device);
        const D3D11_QUERY_DESC desc{ D3D11_QUERY_EVENT, 0 };
        if (FAILED(device->CreateQuery(&desc, &query))) return false;
        for (int set = 0; set < kContextFunctionSets; ++set) {
            threading->SetMultithreadProtected(set == 1);
            // the first gpu command puts the working set into the table. (not a draw call: without shaders it crashes the gpu context.)
            unusedCtx->End(query.Get());
            std::copy_n(*reinterpret_cast<void* const* const*>(unusedCtx), kSlots, sets_[set].begin());
        }
        return true;
    }

    // slot = index of the function in the table of id3d11devicecontext
    ContextFunction at(int slot) const { return { sets_[0][slot], sets_[1][slot] }; }

private:
    static constexpr int kSlots = 115;
    std::array<std::array<void*, kSlots>, kContextFunctionSets> sets_{};
};

// calls before(context, arguments...) ahead of every call of one context function
template <auto Before>
struct ContextHook;

template <class... Args, void (*Before)(ID3D11DeviceContext*, Args...)>
struct ContextHook<Before> {
    // mh_enablehook activates the hook
    static bool create(const ContextFunction& fn) {
        const bool plain = createOne<0>(fn[0]);
        const bool threadProtected = fn[1] == fn[0] || createOne<1>(fn[1]);
        return plain && threadProtected;
    }

private:
    using Fn = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, Args...);
    static inline Fn original_[kContextFunctionSets]{};

    template <int Set>
    static void STDMETHODCALLTYPE detour(ID3D11DeviceContext* ctx, Args... args) {
        Before(ctx, args...);
        original_[Set](ctx, args...);
    }

    template <int Set>
    static bool createOne(void* fn) {
        return fn && MH_CreateHook(fn, reinterpret_cast<void*>(&detour<Set>), reinterpret_cast<void**>(&original_[Set])) == MH_OK;
    }
};
