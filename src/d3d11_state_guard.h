#pragma once
#include <d3d11.h>

// saves the state deadlock has set, unbinds its render targets and puts everything back at the end of the scope
struct D3D11StateGuard {
    ID3D11DeviceContext* ctx = nullptr;
    ID3D11RenderTargetView* rtvs[8]{};
    ID3D11DepthStencilView* dsv = nullptr;
    ID3D11ComputeShader* cs = nullptr;
    ID3D11ClassInstance* csInst[4]{};
    UINT csInstCount = 4;
    ID3D11ShaderResourceView* csSrvs[8]{};
    ID3D11UnorderedAccessView* csUavs[8]{};
    ID3D11Buffer* csCbs[8]{};
    ID3D11SamplerState* csSamps[4]{};
    ID3D11VertexShader* vs = nullptr;
    ID3D11PixelShader* ps = nullptr;
    ID3D11InputLayout* il = nullptr;
    D3D11_PRIMITIVE_TOPOLOGY topo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
    ID3D11BlendState* bs = nullptr;
    FLOAT blendFactor[4]{};
    UINT sampleMask = 0xFFFFFFFFu;
    ID3D11DepthStencilState* dss = nullptr;
    UINT stencilRef = 0;
    ID3D11RasterizerState* rs = nullptr;
    D3D11_VIEWPORT vps[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    UINT numVps = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
    D3D11_RECT rects[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
    UINT numRects = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;

    explicit D3D11StateGuard(ID3D11DeviceContext* c) : ctx(c) {
        ctx->OMGetRenderTargets(8, rtvs, &dsv);
        ctx->CSGetShader(&cs, csInst, &csInstCount);
        ctx->CSGetShaderResources(0, 8, csSrvs);
        ctx->CSGetUnorderedAccessViews(0, 8, csUavs);
        ctx->CSGetConstantBuffers(0, 8, csCbs);
        ctx->CSGetSamplers(0, 4, csSamps);
        ctx->VSGetShader(&vs, nullptr, nullptr);
        ctx->PSGetShader(&ps, nullptr, nullptr);
        ctx->IAGetInputLayout(&il);
        ctx->IAGetPrimitiveTopology(&topo);
        ctx->OMGetBlendState(&bs, blendFactor, &sampleMask);
        ctx->OMGetDepthStencilState(&dss, &stencilRef);
        ctx->RSGetState(&rs);
        ctx->RSGetViewports(&numVps, vps);
        ctx->RSGetScissorRects(&numRects, rects);
        // unbind rtv/dsv before compute/ngx work to avoid read/write hazard
        ID3D11RenderTargetView* nullRtvs[8]{};
        ctx->OMSetRenderTargets(8, nullRtvs, nullptr);
    }

    ~D3D11StateGuard() {
        // clear any uavs bound by ngx or cs before restoring rtvs/dsv
        ID3D11UnorderedAccessView* nullUavs[8]{};
        UINT keepCounts[8] = { (UINT)-1, (UINT)-1, (UINT)-1, (UINT)-1, (UINT)-1, (UINT)-1, (UINT)-1, (UINT)-1 };
        ctx->CSSetUnorderedAccessViews(0, 8, nullUavs, keepCounts);
        ID3D11ShaderResourceView* nullSrvs[8]{};
        ctx->CSSetShaderResources(0, 8, nullSrvs);

        ctx->CSSetShader(cs, csInst, csInstCount);
        ctx->CSSetShaderResources(0, 8, csSrvs);
        ctx->CSSetUnorderedAccessViews(0, 8, csUavs, keepCounts);
        ctx->CSSetConstantBuffers(0, 8, csCbs);
        ctx->CSSetSamplers(0, 4, csSamps);
        ctx->VSSetShader(vs, nullptr, 0);
        ctx->PSSetShader(ps, nullptr, 0);
        ctx->IASetInputLayout(il);
        ctx->IASetPrimitiveTopology(topo);
        ctx->OMSetBlendState(bs, blendFactor, sampleMask);
        ctx->OMSetDepthStencilState(dss, stencilRef);
        ctx->RSSetState(rs);
        ctx->RSSetViewports(numVps, vps);
        ctx->RSSetScissorRects(numRects, rects);
        ctx->OMSetRenderTargets(8, rtvs, dsv);

        for (auto* p : rtvs) if (p) p->Release();
        if (dsv) dsv->Release();
        if (cs) cs->Release();
        for (UINT i = 0; i < csInstCount; ++i) if (csInst[i]) csInst[i]->Release();
        for (auto* p : csSrvs) if (p) p->Release();
        for (auto* p : csUavs) if (p) p->Release();
        for (auto* p : csCbs) if (p) p->Release();
        for (auto* p : csSamps) if (p) p->Release();
        if (vs) vs->Release();
        if (ps) ps->Release();
        if (il) il->Release();
        if (bs) bs->Release();
        if (dss) dss->Release();
        if (rs) rs->Release();
    }
};
