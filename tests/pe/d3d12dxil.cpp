/* D3D12 test of DXIL (shader model 6) shaders and UAV counters. Shaders are
 * compiled at run time with dxcompiler.dll from the executable's directory.
 * BARRIQUE_D3D12=metal for the Metal backend.
 *
 *   aarch64-w64-mingw32-clang++ -O2 d3d12dxil.cpp -o dxil-aarch64/d3d12dxil.exe -ld3d12
 */
#include <windows.h>
#include <d3d12.h>
#include <dxcapi.h>
#include <stdio.h>
#include <string.h>

static ID3D12Device *device;
static ID3D12CommandQueue *queue;
static ID3D12CommandAllocator *alloc;
static ID3D12GraphicsCommandList *list;
static ID3D12Fence *fence;
static UINT64 fence_value;
static ID3D12RootSignature *rs;
static ID3D12DescriptorHeap *heap;
static ID3D12Resource *readback, *zero;
static IDxcCompiler3 *dxc;
static UINT inc;
static int failures;
static char detail[256];

#define SLOTS 8

static void report(const char *name, int ok, const char *text)
{
    printf("%-14s %s %s\n", name, ok ? "ok  " : "FAIL", text);
    if (!ok) ++failures;
}

static ID3D12Resource *buffer(D3D12_HEAP_TYPE type, UINT64 size, D3D12_RESOURCE_FLAGS flags,
        D3D12_RESOURCE_STATES state)
{
    D3D12_HEAP_PROPERTIES props = {type};
    D3D12_RESOURCE_DESC desc = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, size, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
            D3D12_TEXTURE_LAYOUT_ROW_MAJOR, flags};
    ID3D12Resource *r = NULL;

    device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, state, NULL, IID_PPV_ARGS(&r));
    return r;
}

static ID3D12Resource *texture(UINT w, UINT h, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags,
        D3D12_RESOURCE_STATES state)
{
    D3D12_HEAP_PROPERTIES props = {D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC desc = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, w, h, 1, 1, format, {1, 0},
            D3D12_TEXTURE_LAYOUT_UNKNOWN, flags};
    ID3D12Resource *r = NULL;

    device->CreateCommittedResource(&props, D3D12_HEAP_FLAG_NONE, &desc, state, NULL, IID_PPV_ARGS(&r));
    return r;
}

static void submit_and_wait(void)
{
    HANDLE event = CreateEventA(NULL, FALSE, FALSE, NULL);

    list->Close();
    queue->ExecuteCommandLists(1, (ID3D12CommandList **)&list);
    queue->Signal(fence, ++fence_value);
    fence->SetEventOnCompletion(fence_value, event);
    WaitForSingleObject(event, 5000);
    CloseHandle(event);
    alloc->Reset();
    list->Reset(alloc, NULL);
}

static UINT32 *map_readback(void)
{
    void *p;
    readback->Map(0, NULL, &p);
    return (UINT32 *)p;
}

static IDxcBlob *compile(const char *name, const char *src, const wchar_t *profile)
{
    const wchar_t *args[] = {L"-E", L"main", L"-T", profile, L"-Qstrip_reflect", L"-Qstrip_debug"};
    DxcBuffer source = {src, strlen(src), DXC_CP_UTF8};
    IDxcResult *result = NULL;
    IDxcBlobUtf8 *errors = NULL;
    IDxcBlob *blob = NULL;
    HRESULT hr, status;

    if (FAILED(hr = dxc->Compile(&source, args, 6, NULL, IID_PPV_ARGS(&result))))
    {
        printf("%s: Compile hr %#lx\n", name, hr);
        return NULL;
    }
    result->GetStatus(&status);
    if (FAILED(status))
    {
        result->GetOutput(DXC_OUT_ERRORS, IID_PPV_ARGS(&errors), NULL);
        printf("%s: compile failed: %s\n", name, errors ? errors->GetStringPointer() : "");
        if (errors) errors->Release();
        result->Release();
        return NULL;
    }
    result->GetOutput(DXC_OUT_OBJECT, IID_PPV_ARGS(&blob), NULL);
    result->Release();
    return blob;
}

static ID3D12PipelineState *compute_pipeline(const char *name, const char *src)
{
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc = {};
    ID3D12PipelineState *pso = NULL;
    IDxcBlob *blob;
    HRESULT hr;

    if (!(blob = compile(name, src, L"cs_6_0"))) return NULL;
    desc.pRootSignature = rs;
    desc.CS.pShaderBytecode = blob->GetBufferPointer();
    desc.CS.BytecodeLength = blob->GetBufferSize();
    if (FAILED(hr = device->CreateComputePipelineState(&desc, IID_PPV_ARGS(&pso))))
        printf("%s: CreateComputePipelineState hr %#lx\n", name, hr);
    blob->Release();
    return pso;
}

/* 0 = 4 constants b0, 1 = table { UAV u0-u3, SRV t0-t3 } */
static HRESULT create_root_signature(void)
{
    D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 4, 0, 0, 0},
            {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 0, 0, 4}};
    D3D12_ROOT_PARAMETER params[2] = {};
    D3D12_ROOT_SIGNATURE_DESC desc = {2, params, 0, NULL,
            D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
    ID3DBlob *blob, *err;
    HRESULT hr;

    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.Num32BitValues = 4;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[1].DescriptorTable.NumDescriptorRanges = 2;
    params[1].DescriptorTable.pDescriptorRanges = ranges;
    if (FAILED(hr = D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1_0, &blob, &err))) return hr;
    return device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), IID_PPV_ARGS(&rs));
}

static D3D12_CPU_DESCRIPTOR_HANDLE slot(UINT t, UINT i)
{
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = heap->GetCPUDescriptorHandleForHeapStart();
    cpu.ptr += (t * SLOTS + i) * inc;
    return cpu;
}

static void structured_uav(UINT t, UINT i, ID3D12Resource *r, UINT count, ID3D12Resource *counter)
{
    D3D12_UNORDERED_ACCESS_VIEW_DESC u = {DXGI_FORMAT_UNKNOWN, D3D12_UAV_DIMENSION_BUFFER};
    u.Buffer.NumElements = count;
    u.Buffer.StructureByteStride = 4;
    device->CreateUnorderedAccessView(r, counter, &u, slot(t, i));
}

static void bind_table(UINT t, ID3D12PipelineState *pso, const UINT32 *constants)
{
    D3D12_GPU_DESCRIPTOR_HANDLE gpu = heap->GetGPUDescriptorHandleForHeapStart();

    gpu.ptr += t * SLOTS * inc;
    list->SetDescriptorHeaps(1, &heap);
    list->SetComputeRootSignature(rs);
    list->SetPipelineState(pso);
    if (constants) list->SetComputeRoot32BitConstants(0, 4, constants, 0);
    list->SetComputeRootDescriptorTable(1, gpu);
}

static void uav_barrier(void)
{
    D3D12_RESOURCE_BARRIER b = {D3D12_RESOURCE_BARRIER_TYPE_UAV};
    list->ResourceBarrier(1, &b);
}

/* 1: thread group size from DXIL, structured store, system values */
static void test_group(void)
{
    const char *name = "dxil-group";
    ID3D12Resource *out = buffer(D3D12_HEAP_TYPE_DEFAULT, 0x1000, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12PipelineState *pso;
    UINT32 *p, x, y;
    int ok = 1;

    structured_uav(0, 0, out, 1024, NULL);
    if (!(pso = compute_pipeline(name, "RWStructuredBuffer<uint> o : register(u0);\n"
            "[numthreads(32, 2, 1)] void main(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex,\n"
            "        uint3 g : SV_GroupID)\n"
            "{ o[id.y * 64 + id.x] = id.x + id.y * 1000 + gi * 100000 + g.x * 10000000; }\n")))
    {
        report(name, 0, "no pipeline");
        return;
    }
    bind_table(0, pso, NULL);
    list->Dispatch(2, 4, 1);
    list->CopyBufferRegion(readback, 0, out, 0, 64 * 8 * 4);
    submit_and_wait();
    p = map_readback();
    for (y = 0; y < 8 && ok; ++y)
        for (x = 0; x < 64; ++x)
            if (p[y * 64 + x] != x + y * 1000 + ((y & 1) * 32 + (x & 31)) * 100000 + (x / 32) * 10000000)
            {
                ok = 0;
                break;
            }
    sprintf(detail, "[1][33] %u (want %u)", p[64 + 33], 33 + 1000 + 33 * 100000 + 10000000);
    report(name, ok, detail);
    readback->Unmap(0, NULL);
    pso->Release();
    out->Release();
}

/* 2: raw buffers, root constants, groupshared memory, atomics, barriers */
static void test_raw_shared(void)
{
    const char *name = "dxil-raw";
    ID3D12Resource *in = buffer(D3D12_HEAP_TYPE_UPLOAD, 0x1000, D3D12_RESOURCE_FLAG_NONE,
            D3D12_RESOURCE_STATE_GENERIC_READ);
    ID3D12Resource *out = buffer(D3D12_HEAP_TYPE_DEFAULT, 0x1000, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    D3D12_UNORDERED_ACCESS_VIEW_DESC u = {DXGI_FORMAT_R32_TYPELESS, D3D12_UAV_DIMENSION_BUFFER};
    D3D12_SHADER_RESOURCE_VIEW_DESC s = {DXGI_FORMAT_R32_TYPELESS, D3D12_SRV_DIMENSION_BUFFER,
            D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
    static const UINT32 constants[4] = {3, 7, 0, 0};
    ID3D12PipelineState *pso;
    UINT32 *data, *p, i, sum = 0;
    int ok = 1;

    in->Map(0, NULL, (void **)&data);
    for (i = 0; i < 1024; ++i) data[i] = i * 2 + 1;
    for (i = 0; i < 64; ++i) sum += i * 2 + 1;
    u.Buffer.NumElements = 1024;
    u.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    s.Buffer.NumElements = 1024;
    s.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
    device->CreateUnorderedAccessView(out, NULL, &u, slot(1, 0));
    device->CreateShaderResourceView(in, &s, slot(1, 4));
    if (!(pso = compute_pipeline(name, "cbuffer c : register(b0) { uint4 k; };\n"
            "ByteAddressBuffer i : register(t0);\nRWByteAddressBuffer o : register(u0);\n"
            "groupshared uint total;\n"
            "[numthreads(64, 1, 1)] void main(uint3 id : SV_DispatchThreadID, uint gi : SV_GroupIndex)\n"
            "{ if (!gi) total = 0;\n"
            "  GroupMemoryBarrierWithGroupSync();\n"
            "  uint v = i.Load(id.x * 4);\n"
            "  InterlockedAdd(total, v);\n"
            "  GroupMemoryBarrierWithGroupSync();\n"
            "  o.Store2(id.x * 8, uint2(v * k.x + k.y, total)); }\n")))
    {
        report(name, 0, "no pipeline");
        return;
    }
    bind_table(1, pso, constants);
    list->Dispatch(1, 1, 1);
    list->CopyBufferRegion(readback, 0, out, 0, 64 * 8);
    submit_and_wait();
    p = map_readback();
    for (i = 0; i < 64; ++i)
        if (p[i * 2] != (i * 2 + 1) * 3 + 7 || p[i * 2 + 1] != sum) ok = 0;
    sprintf(detail, "[5] %u %u (want %u %u)", p[10], p[11], 11 * 3 + 7, sum);
    report(name, ok, detail);
    readback->Unmap(0, NULL);
    pso->Release();
    in->Release();
    out->Release();
}

/* 3: typed texture UAV write, SRV load and GetDimensions */
static void test_texture(void)
{
    const char *name = "dxil-tex";
    ID3D12Resource *tex = texture(16, 8, DXGI_FORMAT_R32G32B32A32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12Resource *out = buffer(D3D12_HEAP_TYPE_DEFAULT, 0x1000, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    D3D12_UNORDERED_ACCESS_VIEW_DESC u = {DXGI_FORMAT_R32G32B32A32_FLOAT, D3D12_UAV_DIMENSION_TEXTURE2D};
    D3D12_SHADER_RESOURCE_VIEW_DESC s = {DXGI_FORMAT_R32G32B32A32_FLOAT, D3D12_SRV_DIMENSION_TEXTURE2D,
            D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
    ID3D12PipelineState *write, *read;
    float *f;
    UINT32 *p;

    device->CreateUnorderedAccessView(tex, NULL, &u, slot(2, 0));
    structured_uav(2, 1, out, 1024, NULL);
    s.Texture2D.MipLevels = 1;
    device->CreateShaderResourceView(tex, &s, slot(2, 4));
    write = compute_pipeline("dxil-tex-w", "RWTexture2D<float4> t : register(u0);\n"
            "[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID)\n"
            "{ t[id.xy] = float4(id.x, id.y, id.x * id.y, 0.5); }\n");
    read = compute_pipeline("dxil-tex-r", "Texture2D<float4> t : register(t0);\n"
            "RWStructuredBuffer<uint> o : register(u1);\n"
            "[numthreads(1, 1, 1)] void main()\n"
            "{ uint w, h, n; t.GetDimensions(0, w, h, n); float4 v = t.Load(int3(5, 3, 0));\n"
            "  o[0] = w; o[1] = h; o[2] = n; o[3] = asuint(v.x); o[4] = asuint(v.y); o[5] = asuint(v.z);\n"
            "  o[6] = asuint(v.w); }\n");
    if (!write || !read)
    {
        report(name, 0, "no pipeline");
        return;
    }
    bind_table(2, write, NULL);
    list->Dispatch(2, 1, 1);
    uav_barrier();
    bind_table(2, read, NULL);
    list->Dispatch(1, 1, 1);
    list->CopyBufferRegion(readback, 0, out, 0, 32);
    submit_and_wait();
    p = map_readback();
    f = (float *)p;
    sprintf(detail, "dims %ux%u levels %u, (5,3) %.1f %.1f %.1f %.1f", p[0], p[1], p[2], f[3], f[4], f[5], f[6]);
    report(name, p[0] == 16 && p[1] == 8 && p[2] == 1 && f[3] == 5 && f[4] == 3 && f[5] == 15 && f[6] == 0.5f,
            detail);
    readback->Unmap(0, NULL);
    write->Release();
    read->Release();
    tex->Release();
    out->Release();
}

/* 4: Append/Consume buffers: UAV counters, CopyStructureCount */
static void test_counters(void)
{
    const char *name = "uav-counter";
    ID3D12Resource *items = buffer(D3D12_HEAP_TYPE_DEFAULT, 0x1000, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12Resource *counter = buffer(D3D12_HEAP_TYPE_DEFAULT, 0x1000, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12Resource *out = buffer(D3D12_HEAP_TYPE_DEFAULT, 0x1000, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12PipelineState *append, *consume;
    UINT32 *p, i, seen[64] = {0};
    int ok = 1;

    /* counter at offset 256: start at 0 (copy from the zero buffer) */
    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC u = {DXGI_FORMAT_UNKNOWN, D3D12_UAV_DIMENSION_BUFFER};
        u.Buffer.NumElements = 1024;
        u.Buffer.StructureByteStride = 4;
        u.Buffer.CounterOffsetInBytes = 256;
        device->CreateUnorderedAccessView(items, counter, &u, slot(3, 0));
    }
    structured_uav(3, 1, out, 1024, NULL);
    append = compute_pipeline("uav-append", "AppendStructuredBuffer<uint> a : register(u0);\n"
            "[numthreads(64, 1, 1)] void main(uint3 id : SV_DispatchThreadID)\n"
            "{ if (id.x % 3 == 0) a.Append(id.x); }\n");
    consume = compute_pipeline("uav-consume", "ConsumeStructuredBuffer<uint> c : register(u0);\n"
            "RWStructuredBuffer<uint> o : register(u1);\n"
            "[numthreads(4, 1, 1)] void main(uint3 id : SV_DispatchThreadID)\n"
            "{ o[id.x] = c.Consume() + 1000; }\n");
    if (!append || !consume)
    {
        report(name, 0, "no pipeline");
        return;
    }
    list->CopyBufferRegion(counter, 0, zero, 0, 0x1000);
    uav_barrier();
    bind_table(3, append, NULL);
    list->Dispatch(1, 1, 1);
    uav_barrier();
    list->CopyBufferRegion(readback, 0, items, 0, 22 * 4);
    list->CopyBufferRegion(readback, 256, counter, 256, 4);
    bind_table(3, consume, NULL);
    list->Dispatch(1, 1, 1);
    uav_barrier();
    list->CopyBufferRegion(readback, 512, counter, 256, 4);
    list->CopyBufferRegion(readback, 1024, out, 0, 16);
    submit_and_wait();
    p = map_readback();
    for (i = 0; i < 22; ++i)
    {
        if (p[i] >= 64 || p[i] % 3 || seen[p[i]]++) ok = 0;
    }
    if (p[64] != 22 || p[128] != 18) ok = 0;
    for (i = 0; i < 4; ++i)
        if (p[256 + i] < 1000 || (p[256 + i] - 1000) % 3) ok = 0;
    sprintf(detail, "count %u after consume %u, items %u %u, consumed %u", p[64], p[128], p[0], p[1], p[256]);
    report(name, ok, detail);
    readback->Unmap(0, NULL);
    append->Release();
    consume->Release();
    items->Release();
    counter->Release();
    out->Release();
}

/* 5: DXIL vertex and pixel shaders */
static void test_draw(void)
{
    const char *name = "dxil-draw";
    D3D12_GRAPHICS_PIPELINE_STATE_DESC gd = {};
    D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
    D3D12_VIEWPORT vp = {0, 0, 16, 16, 0, 1};
    D3D12_RECT sc = {0, 0, 16, 16};
    static const UINT32 constants[4] = {0x3f800000, 0x3f000000, 0, 0};    /* 1.0, 0.5 */
    D3D12_TEXTURE_COPY_LOCATION dst = {readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}, src = {};
    ID3D12DescriptorHeap *rtv_heap;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv;
    ID3D12PipelineState *pso;
    IDxcBlob *vs, *ps;
    ID3D12Resource *rt;
    UINT32 *p;
    HRESULT hr;

    rt = texture(16, 16, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET,
            D3D12_RESOURCE_STATE_RENDER_TARGET);
    device->CreateDescriptorHeap(&hd, IID_PPV_ARGS(&rtv_heap));
    rtv = rtv_heap->GetCPUDescriptorHandleForHeapStart();
    device->CreateRenderTargetView(rt, NULL, rtv);
    vs = compile("dxil-vs", "struct o { float4 pos : SV_Position; float2 uv : TEXCOORD0; };\n"
            "o main(uint id : SV_VertexID)\n"
            "{ o r; r.uv = float2((id << 1) & 2, id & 2); r.pos = float4(r.uv * float2(2, -2) + float2(-1, 1), 0, 1);\n"
            "  return r; }\n", L"vs_6_0");
    ps = compile("dxil-ps", "cbuffer c : register(b0) { float4 k; };\n"
            "float4 main(float4 pos : SV_Position, float2 uv : TEXCOORD0) : SV_Target\n"
            "{ return float4(k.x, k.y, uv.x > 0.5 ? 1.0 : 0.0, 1.0); }\n", L"ps_6_0");
    if (!vs || !ps || !rt) return report(name, 0, "setup failed");
    gd.pRootSignature = rs;
    gd.VS.pShaderBytecode = vs->GetBufferPointer();
    gd.VS.BytecodeLength = vs->GetBufferSize();
    gd.PS.pShaderBytecode = ps->GetBufferPointer();
    gd.PS.BytecodeLength = ps->GetBufferSize();
    gd.BlendState.RenderTarget[0].RenderTargetWriteMask = 0xf;
    gd.SampleMask = ~0u;
    gd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    gd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    gd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    gd.NumRenderTargets = 1;
    gd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    gd.SampleDesc.Count = 1;
    if (FAILED(hr = device->CreateGraphicsPipelineState(&gd, IID_PPV_ARGS(&pso))))
    {
        sprintf(detail, "CreateGraphicsPipelineState hr %#lx", hr);
        return report(name, 0, detail);
    }
    list->SetGraphicsRootSignature(rs);
    list->SetPipelineState(pso);
    list->SetGraphicsRoot32BitConstants(0, 4, constants, 0);
    list->OMSetRenderTargets(1, &rtv, FALSE, NULL);
    list->RSSetViewports(1, &vp);
    list->RSSetScissorRects(1, &sc);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->DrawInstanced(3, 1, 0, 0);
    {
        D3D12_RESOURCE_BARRIER b = {D3D12_RESOURCE_BARRIER_TYPE_TRANSITION};
        b.Transition.pResource = rt;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        list->ResourceBarrier(1, &b);
    }
    src.pResource = rt;
    dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    dst.PlacedFootprint.Footprint.Width = 16;
    dst.PlacedFootprint.Footprint.Height = 16;
    dst.PlacedFootprint.Footprint.Depth = 1;
    dst.PlacedFootprint.Footprint.RowPitch = 256;
    list->CopyTextureRegion(&dst, 0, 0, 0, &src, NULL);
    submit_and_wait();
    p = map_readback();
    /* left half: uv.x < 0.5 → blue 0; right half → blue 1 */
    sprintf(detail, "(2,2) %08x (13,2) %08x", p[2 * 64 + 2], p[2 * 64 + 13]);
    report(name, (p[2 * 64 + 2] & 0xffff00ff) == 0xff0000ff && (p[2 * 64 + 13] & 0xffff00ff) == 0xffff00ff
            && ((p[2 * 64 + 2] >> 8) & 0xff) >= 0x7f && ((p[2 * 64 + 2] >> 8) & 0xff) <= 0x80, detail);
    readback->Unmap(0, NULL);
    pso->Release();
    rtv_heap->Release();
    rt->Release();
}


/* 6: wave intrinsics, half conversions, rcp, integer mad, bit reverse, isnan */
static void test_ops(void)
{
    const char *name = "dxil-ops";
    static const UINT32 constants[4] = {0xf0f0f0f0, 5, 7, 3};
    ID3D12Resource *out = buffer(D3D12_HEAP_TYPE_DEFAULT, 0x1000, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12PipelineState *pso;
    UINT32 *p, lane, base, sum, i;
    int ok = 1;

    structured_uav(0, 0, out, 1024, NULL);
    if (!(pso = compute_pipeline(name, "RWStructuredBuffer<uint> o : register(u0);\n"
            "cbuffer c : register(b0) { uint4 k; };\n"
            "[numthreads(64, 1, 1)] void main(uint gi : SV_GroupIndex)\n"
            "{\n"
            "    uint lane = WaveGetLaneIndex(), b = gi * 8;\n"
            "    uint4 ballot = WaveActiveBallot(gi & 1);\n"
            "    o[b + 0] = lane | (WaveGetLaneCount() << 8) | (WaveIsFirstLane() ? 0x10000 : 0);\n"
            "    o[b + 1] = WaveActiveSum(gi);\n"
            "    o[b + 2] = WavePrefixSum(gi);\n"
            "    o[b + 3] = WaveReadLaneAt(gi * 3, k.y);\n"
            "    o[b + 4] = ballot.x | (WavePrefixCountBits(gi & 1) << 24);\n"
            "    o[b + 5] = WaveActiveMax(gi) | (WaveActiveAllEqual(k.x) ? 0x100 : 0) | (WaveActiveAnyTrue(gi == k.w) ? 0x200 : 0)\n"
            "            | (WaveActiveAllTrue(gi < 1000) ? 0x400 : 0) | (WaveActiveCountBits(gi < k.z) << 16);\n"
            "    o[b + 6] = f32tof16(f16tof32(0x3c00 + gi) * 2.0f) ^ (uint)(rcp((float)(k.y - 1)) * 1000.0f) << 16;\n"
            "    o[b + 7] = (uint)mad((int)gi, (int)k.z, (int)k.w) | (reversebits(k.w) & 0xff000000)\n"
            "            | (isnan(asfloat(k.x | 0x7f800000)) ? 0x10000 : 0);\n"
            "}\n")))
    {
        report(name, 0, "no pipeline");
        return;
    }
    bind_table(0, pso, constants);
    list->Dispatch(1, 1, 1);
    list->CopyBufferRegion(readback, 0, out, 0, 64 * 8 * 4);
    submit_and_wait();
    p = map_readback();
    detail[0] = 0;
    for (i = 0; i < 64 && ok; ++i)
    {
        UINT32 *v = p + i * 8, e[8], h;
        float f;

        lane = i % 32;
        base = i - lane;
        sum = 0;
        for (UINT32 j = 0; j < 32; ++j) sum += base + j;
        e[0] = lane | (32 << 8) | (lane ? 0 : 0x10000);
        e[1] = sum;
        e[2] = 0;
        for (UINT32 j = 0; j < lane; ++j) e[2] += base + j;
        e[3] = (base + 5) * 3;
        e[4] = 0xaaaaaaaa | ((lane / 2) << 24);
        e[5] = (base + 31) | 0x100 | 0x200 * (base <= 3 && 3 < base + 32) | 0x400
                | ((base == 0 ? 7 : 0) << 16);
        /* half(1 + i/1024) * 2, as a half bit pattern */
        h = 0x4000 + i;
        f = 250.0f;
        e[6] = h ^ ((UINT32)f << 16);
        e[7] = (i * 7 + 3) | 0xc0000000 | 0x10000;
        for (UINT32 j = 0; j < 8; ++j)
            if (v[j] != e[j])
            {
                sprintf(detail, "thread %u slot %u: %#x, expected %#x", i, j, v[j], e[j]);
                ok = 0;
                break;
            }
    }
    report(name, ok, ok ? "wave/half/rcp/mad/bits" : detail);
    readback->Unmap(0, NULL);
    pso->Release();
    out->Release();
}


/* 7: dynamically indexed descriptor arrays (SRV buffers and UAVs) */
static void test_indexing(void)
{
    const char *name = "dxil-index";
    ID3D12Resource *in[3], *out[2];
    D3D12_SHADER_RESOURCE_VIEW_DESC s = {DXGI_FORMAT_R32_UINT, D3D12_SRV_DIMENSION_BUFFER,
            D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
    D3D12_UNORDERED_ACCESS_VIEW_DESC u = {DXGI_FORMAT_R32_UINT, D3D12_UAV_DIMENSION_BUFFER};
    static const UINT32 constants[4] = {1, 0, 0, 0};
    ID3D12PipelineState *pso;
    UINT32 *data, *p, i, j;
    int ok = 1;

    s.Buffer.NumElements = 64;
    u.Buffer.NumElements = 64;
    for (i = 0; i < 3; ++i)
    {
        in[i] = buffer(D3D12_HEAP_TYPE_UPLOAD, 0x1000, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
        in[i]->Map(0, NULL, (void **)&data);
        for (j = 0; j < 64; ++j) data[j] = (i + 1) * 1000 + j;
        device->CreateShaderResourceView(in[i], &s, slot(2, 4 + i));
    }
    for (i = 0; i < 2; ++i)
    {
        out[i] = buffer(D3D12_HEAP_TYPE_DEFAULT, 0x1000, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
                D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        device->CreateUnorderedAccessView(out[i], NULL, &u, slot(2, i));
    }
    if (!(pso = compute_pipeline(name, "cbuffer c : register(b0) { uint4 k; };\n"
            "Buffer<uint> t[3] : register(t0);\nRWBuffer<uint> o[2] : register(u0);\n"
            "[numthreads(64, 1, 1)] void main(uint gi : SV_GroupIndex)\n"
            "{ o[gi & 1][gi] = t[gi % 3][gi] + t[k.x][gi] * 0x10000; }\n")))
    {
        report(name, 0, "no pipeline");
        return;
    }
    bind_table(2, pso, constants);
    list->Dispatch(1, 1, 1);
    list->CopyBufferRegion(readback, 0, out[0], 0, 256);
    list->CopyBufferRegion(readback, 256, out[1], 0, 256);
    submit_and_wait();
    p = map_readback();
    detail[0] = 0;
    for (i = 0; i < 64 && ok; ++i)
    {
        UINT32 v = p[(i & 1) * 64 + i], e = ((i % 3) + 1) * 1000 + i + (2000 + i) * 0x10000;
        if (v != e)
        {
            sprintf(detail, "[%u] %#x, expected %#x", i, v, e);
            ok = 0;
        }
    }
    report(name, ok, ok ? "srv/uav arrays" : detail);
    readback->Unmap(0, NULL);
    pso->Release();
    for (i = 0; i < 3; ++i) in[i]->Release();
    for (i = 0; i < 2; ++i) out[i]->Release();
}

int main(void)
{
    D3D12_COMMAND_QUEUE_DESC queue_desc = {D3D12_COMMAND_LIST_TYPE_DIRECT};
    D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8 * SLOTS,
            D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    DxcCreateInstanceProc create;
    HMODULE module;
    void *z;
    HRESULT hr;

    if (!(module = LoadLibraryA("dxcompiler.dll"))
            || !(create = (DxcCreateInstanceProc)GetProcAddress(module, "DxcCreateInstance"))
            || FAILED(create(CLSID_DxcCompiler, IID_PPV_ARGS(&dxc))))
    {
        printf("no dxcompiler.dll\n");
        return 1;
    }
    if (FAILED(hr = D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0, IID_PPV_ARGS(&device))))
    {
        printf("D3D12CreateDevice hr %#lx\n", hr);
        return 1;
    }
    device->CreateCommandQueue(&queue_desc, IID_PPV_ARGS(&queue));
    device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&alloc));
    device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, NULL, IID_PPV_ARGS(&list));
    device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&fence));
    if (FAILED(hr = create_root_signature()))
    {
        printf("root signature hr %#lx\n", hr);
        return 1;
    }
    device->CreateDescriptorHeap(&heap_desc, IID_PPV_ARGS(&heap));
    inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    readback = buffer(D3D12_HEAP_TYPE_READBACK, 0x10000, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_COPY_DEST);
    zero = buffer(D3D12_HEAP_TYPE_UPLOAD, 0x1000, D3D12_RESOURCE_FLAG_NONE, D3D12_RESOURCE_STATE_GENERIC_READ);
    zero->Map(0, NULL, &z);
    memset(z, 0, 0x1000);

    test_group();
    test_raw_shared();
    test_texture();
    test_counters();
    test_draw();
    test_ops();
    test_indexing();

    printf("RESULT %s (%d failures)\n", failures ? "FAIL" : "ok", failures);
    return failures;
}
