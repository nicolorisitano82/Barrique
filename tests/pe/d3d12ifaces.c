/* D3D12 test of the newer interfaces: ID3D12Device1-5 and
 * ID3D12GraphicsCommandList1-4. BARRIQUE_D3D12=metal for the Metal backend.
 *
 *   aarch64-w64-mingw32-clang -O2 d3d12ifaces.c -o d3d12ifaces.exe -ld3d12
 */
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <stdio.h>

#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))

typedef HRESULT (WINAPI *compile_fn)(const void *, SIZE_T, const char *, const D3D_SHADER_MACRO *, ID3DInclude *,
        const char *, const char *, UINT, UINT, ID3DBlob **, ID3DBlob **);

static ID3D12Device5 *device;
static ID3D12CommandQueue *queue;
static ID3D12CommandAllocator *alloc;
static ID3D12GraphicsCommandList4 *list;
static ID3D12Fence *fence;
static UINT64 fence_value;
static ID3D12RootSignature *rs;
static ID3D12DescriptorHeap *heap, *rtv_heap;
static ID3D12Resource *readback;
static compile_fn D3DCompileF;
static int failures;
static char detail[256];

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

    ID3D12Device5_CreateCommittedResource(device, &props, D3D12_HEAP_FLAG_NONE, &desc, state, NULL,
            &IID_ID3D12Resource, (void **)&r);
    return r;
}

static ID3D12Resource *render_target(UINT size, UINT samples, D3D12_RESOURCE_FLAGS flags)
{
    D3D12_HEAP_PROPERTIES props = {D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC desc = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, size, size, 1, 1,
            DXGI_FORMAT_R8G8B8A8_UNORM, {samples, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, flags};
    ID3D12Resource *r = NULL;

    ID3D12Device5_CreateCommittedResource(device, &props, D3D12_HEAP_FLAG_NONE, &desc,
            D3D12_RESOURCE_STATE_RENDER_TARGET, NULL, &IID_ID3D12Resource, (void **)&r);
    return r;
}

static void submit_and_wait(void)
{
    HANDLE event = CreateEventA(NULL, FALSE, FALSE, NULL);

    ID3D12GraphicsCommandList4_Close(list);
    ID3D12CommandQueue_ExecuteCommandLists(queue, 1, (ID3D12CommandList **)&list);
    ID3D12CommandQueue_Signal(queue, fence, ++fence_value);
    ID3D12Fence_SetEventOnCompletion(fence, fence_value, event);
    WaitForSingleObject(event, 5000);
    CloseHandle(event);
    ID3D12CommandAllocator_Reset(alloc);
    ID3D12GraphicsCommandList4_Reset(list, alloc, NULL);
}

static UINT32 *map_readback(void)
{
    UINT32 *p;
    ID3D12Resource_Map(readback, 0, NULL, (void **)&p);
    return p;
}

static void copy_rt(ID3D12Resource *rt, UINT size)
{
    D3D12_TEXTURE_COPY_LOCATION dst = {readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}, src = {rt};
    D3D12_RESOURCE_BARRIER b = {D3D12_RESOURCE_BARRIER_TYPE_TRANSITION};

    b.Transition.pResource = rt;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    ID3D12GraphicsCommandList4_ResourceBarrier(list, 1, &b);
    dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    dst.PlacedFootprint.Footprint.Width = size;
    dst.PlacedFootprint.Footprint.Height = size;
    dst.PlacedFootprint.Footprint.Depth = 1;
    dst.PlacedFootprint.Footprint.RowPitch = 256;
    ID3D12GraphicsCommandList4_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
}

static D3D12_CPU_DESCRIPTOR_HANDLE rtv(UINT i)
{
    D3D12_CPU_DESCRIPTOR_HANDLE h;

    rtv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(rtv_heap, &h);
    h.ptr += i * ID3D12Device5_GetDescriptorHandleIncrementSize(device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    return h;
}

static ID3DBlob *compile(const char *src, const char *target)
{
    ID3DBlob *blob = NULL, *err = NULL;

    if (FAILED(D3DCompileF(src, strlen(src), NULL, NULL, NULL, "main", target, 0, 0, &blob, &err)))
        printf("compile failed %s\n", err ? (char *)ID3D10Blob_GetBufferPointer(err) : "");
    return blob;
}

/* 0 = 4 constants b0, 1 = root UAV u0 */
static HRESULT create_root_signature(void)
{
    D3D12_ROOT_PARAMETER params[2] = {0};
    D3D12_ROOT_SIGNATURE_DESC desc = {2, params, 0, NULL, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
    ID3DBlob *blob, *err;
    HRESULT hr;

    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.Num32BitValues = 4;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    if (FAILED(hr = D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1_0, &blob, &err))) return hr;
    return ID3D12Device5_CreateRootSignature(device, 0, ID3D10Blob_GetBufferPointer(blob),
            ID3D10Blob_GetBufferSize(blob), &IID_ID3D12RootSignature, (void **)&rs);
}

static void test_interfaces(void)
{
    static const GUID *device_iids[] = {&IID_ID3D12Device, &IID_ID3D12Device1, &IID_ID3D12Device2,
            &IID_ID3D12Device3, &IID_ID3D12Device4, &IID_ID3D12Device5};
    static const GUID *list_iids[] = {&IID_ID3D12GraphicsCommandList, &IID_ID3D12GraphicsCommandList1,
            &IID_ID3D12GraphicsCommandList2, &IID_ID3D12GraphicsCommandList3, &IID_ID3D12GraphicsCommandList4,
            &IID_ID3D12CommandList};
    D3D12_FEATURE_DATA_SHADER_MODEL sm = {D3D_SHADER_MODEL_6_5};
    D3D12_FEATURE_DATA_D3D12_OPTIONS5 o5;
    D3D12_FEATURE_DATA_D3D12_OPTIONS7 o7;
    D3D12_FEATURE_DATA_FORMAT_SUPPORT fs = {DXGI_FORMAT_D32_FLOAT};
    D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS ms = {DXGI_FORMAT_R8G8B8A8_UNORM, 4};
    int ok = 1, bad = -1;
    IUnknown *unk;
    UINT i;

    for (i = 0; i < ARRAY_SIZE(device_iids); ++i)
    {
        if (FAILED(ID3D12Device5_QueryInterface(device, device_iids[i], (void **)&unk))) { ok = 0; bad = i; }
        else IUnknown_Release(unk);
    }
    for (i = 0; i < ARRAY_SIZE(list_iids); ++i)
    {
        if (FAILED(ID3D12GraphicsCommandList4_QueryInterface(list, list_iids[i], (void **)&unk))) { ok = 0; bad = 10 + i; }
        else IUnknown_Release(unk);
    }
    if (FAILED(ID3D12Device5_CheckFeatureSupport(device, D3D12_FEATURE_SHADER_MODEL, &sm, sizeof(sm)))
            || FAILED(ID3D12Device5_CheckFeatureSupport(device, D3D12_FEATURE_D3D12_OPTIONS5, &o5, sizeof(o5)))
            || FAILED(ID3D12Device5_CheckFeatureSupport(device, D3D12_FEATURE_D3D12_OPTIONS7, &o7, sizeof(o7)))
            || FAILED(ID3D12Device5_CheckFeatureSupport(device, D3D12_FEATURE_FORMAT_SUPPORT, &fs, sizeof(fs)))
            || FAILED(ID3D12Device5_CheckFeatureSupport(device, D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS,
            &ms, sizeof(ms))))
    {
        ok = 0;
        bad = 20;
    }
    sprintf(detail, "bad %d, shader model %#x, raytracing %#x, mesh %#x, D32 %#x, 4x quality %u", bad,
            sm.HighestShaderModel, o5.RaytracingTier, o7.MeshShaderTier, fs.Support1, ms.NumQualityLevels);
    report("interfaces", ok && sm.HighestShaderModel >= D3D_SHADER_MODEL_5_1
            && (fs.Support1 & D3D12_FORMAT_SUPPORT1_DEPTH_STENCIL) && ms.NumQualityLevels == 1, detail);
}

#define SUBOBJECT(name, T) struct __attribute__((aligned(sizeof(void *)))) \
        { D3D12_PIPELINE_STATE_SUBOBJECT_TYPE type; T value; } name

/* pipeline state streams, compute and graphics, and a list made by CreateCommandList1 */
static void test_streams(void)
{
    const char *name = "pso-stream";
    struct
    {
        SUBOBJECT(rs, ID3D12RootSignature *);
        SUBOBJECT(cs, D3D12_SHADER_BYTECODE);
    } cstream;
    struct
    {
        SUBOBJECT(rs, ID3D12RootSignature *);
        SUBOBJECT(vs, D3D12_SHADER_BYTECODE);
        SUBOBJECT(ps, D3D12_SHADER_BYTECODE);
        SUBOBJECT(raster, D3D12_RASTERIZER_DESC);
        SUBOBJECT(ds, D3D12_DEPTH_STENCIL_DESC1);
        SUBOBJECT(formats, struct D3D12_RT_FORMAT_ARRAY);
        SUBOBJECT(topology, D3D12_PRIMITIVE_TOPOLOGY_TYPE);
    } gstream;
    D3D12_PIPELINE_STATE_STREAM_DESC sd;
    ID3D12PipelineState *cpso = NULL, *gpso = NULL;
    ID3D12GraphicsCommandList4 *list1;
    ID3D12Resource *out, *rt;
    ID3DBlob *cs, *vs, *ps;
    D3D12_VIEWPORT vp = {0, 0, 16, 16, 0, 1};
    D3D12_RECT sc = {0, 0, 16, 16};
    D3D12_CPU_DESCRIPTOR_HANDLE h = rtv(0);
    static const UINT32 k[4] = {0x3f800000, 0x3f000000, 0, 0};
    UINT32 *p;
    HRESULT hr;

    cs = compile("RWStructuredBuffer<uint> o : register(u0);\n"
            "[numthreads(16, 1, 1)] void main(uint i : SV_DispatchThreadID) { o[i] = i * 3; }\n", "cs_5_0");
    vs = compile("float4 main(uint id : SV_VertexID) : SV_Position\n"
            "{ float2 p = float2((id << 1) & 2, id & 2); return float4(p * 2.0 - 1.0, 0.5, 1.0); }\n", "vs_5_0");
    ps = compile("cbuffer c : register(b0) { float4 k; };\n"
            "float4 main() : SV_Target { return float4(k.y, k.x, 0, 1); }\n", "ps_5_0");
    memset(&cstream, 0, sizeof(cstream));
    cstream.rs.type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE;
    cstream.rs.value = rs;
    cstream.cs.type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_CS;
    cstream.cs.value.pShaderBytecode = ID3D10Blob_GetBufferPointer(cs);
    cstream.cs.value.BytecodeLength = ID3D10Blob_GetBufferSize(cs);
    sd.SizeInBytes = sizeof(cstream);
    sd.pPipelineStateSubobjectStream = &cstream;
    if (FAILED(hr = ID3D12Device5_CreatePipelineState(device, &sd, &IID_ID3D12PipelineState, (void **)&cpso)))
        printf("compute stream hr %#lx\n", hr);

    memset(&gstream, 0, sizeof(gstream));
    gstream.rs.type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_ROOT_SIGNATURE;
    gstream.rs.value = rs;
    gstream.vs.type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_VS;
    gstream.vs.value.pShaderBytecode = ID3D10Blob_GetBufferPointer(vs);
    gstream.vs.value.BytecodeLength = ID3D10Blob_GetBufferSize(vs);
    gstream.ps.type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PS;
    gstream.ps.value.pShaderBytecode = ID3D10Blob_GetBufferPointer(ps);
    gstream.ps.value.BytecodeLength = ID3D10Blob_GetBufferSize(ps);
    gstream.raster.type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RASTERIZER;
    gstream.raster.value.FillMode = D3D12_FILL_MODE_SOLID;
    gstream.raster.value.CullMode = D3D12_CULL_MODE_NONE;
    gstream.raster.value.DepthClipEnable = TRUE;
    gstream.ds.type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_DEPTH_STENCIL1;  /* depth off */
    gstream.formats.type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_RENDER_TARGET_FORMATS;
    gstream.formats.value.NumRenderTargets = 1;
    gstream.formats.value.RTFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    gstream.topology.type = D3D12_PIPELINE_STATE_SUBOBJECT_TYPE_PRIMITIVE_TOPOLOGY;
    gstream.topology.value = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    sd.SizeInBytes = sizeof(gstream);
    sd.pPipelineStateSubobjectStream = &gstream;
    if (FAILED(hr = ID3D12Device5_CreatePipelineState(device, &sd, &IID_ID3D12PipelineState, (void **)&gpso)))
        printf("graphics stream hr %#lx\n", hr);
    if (!cpso || !gpso)
    {
        report(name, 0, "no pipelines");
        return;
    }

    /* a list created closed */
    if (FAILED(hr = ID3D12Device5_CreateCommandList1(device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT,
            D3D12_COMMAND_LIST_FLAG_NONE, &IID_ID3D12GraphicsCommandList4, (void **)&list1)))
    {
        sprintf(detail, "CreateCommandList1 hr %#lx", hr);
        report(name, 0, detail);
        return;
    }
    ID3D12GraphicsCommandList4_Release(list);
    list = list1;
    ID3D12GraphicsCommandList4_Reset(list, alloc, NULL);

    out = buffer(D3D12_HEAP_TYPE_DEFAULT, 0x1000, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    rt = render_target(16, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    ID3D12Device5_CreateRenderTargetView(device, rt, NULL, h);
    ID3D12GraphicsCommandList4_SetComputeRootSignature(list, rs);
    ID3D12GraphicsCommandList4_SetPipelineState(list, cpso);
    ID3D12GraphicsCommandList4_SetComputeRootUnorderedAccessView(list, 1, ID3D12Resource_GetGPUVirtualAddress(out));
    ID3D12GraphicsCommandList4_Dispatch(list, 1, 1, 1);
    ID3D12GraphicsCommandList4_CopyBufferRegion(list, readback, 8192, out, 0, 64);
    ID3D12GraphicsCommandList4_SetGraphicsRootSignature(list, rs);
    ID3D12GraphicsCommandList4_SetPipelineState(list, gpso);
    ID3D12GraphicsCommandList4_SetGraphicsRoot32BitConstants(list, 0, 4, k, 0);
    ID3D12GraphicsCommandList4_OMSetRenderTargets(list, 1, &h, FALSE, NULL);
    ID3D12GraphicsCommandList4_RSSetViewports(list, 1, &vp);
    ID3D12GraphicsCommandList4_RSSetScissorRects(list, 1, &sc);
    ID3D12GraphicsCommandList4_IASetPrimitiveTopology(list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D12GraphicsCommandList4_DrawInstanced(list, 3, 1, 0, 0);
    copy_rt(rt, 16);
    submit_and_wait();
    p = map_readback();
    sprintf(detail, "cs [5] %u, pixel %08x (want 15, ff00ff80)", p[2048 + 5], p[3 * 64 + 3]);
    report(name, p[2048 + 5] == 15 && (p[3 * 64 + 3] & 0xffffff00) == 0xff00ff00
            && (p[3 * 64 + 3] & 0xff) >= 0x7f && (p[3 * 64 + 3] & 0xff) <= 0x80, detail);
    ID3D12Resource_Unmap(readback, 0, NULL);
    ID3D12PipelineState_Release(cpso);
    ID3D12PipelineState_Release(gpso);
    ID3D12Resource_Release(out);
    ID3D12Resource_Release(rt);
}

/* render passes with clears, resolve of a 4x render target, WriteBufferImmediate */
static void test_passes(void)
{
    const char *name = "passes";
    D3D12_RENDER_PASS_RENDER_TARGET_DESC rtd = {0};
    D3D12_WRITEBUFFERIMMEDIATE_PARAMETER writes[2];
    ID3D12Resource *ms, *single, *buf;
    D3D12_RESOURCE_BARRIER b = {D3D12_RESOURCE_BARRIER_TYPE_TRANSITION};
    UINT32 *p;

    ms = render_target(16, 4, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    single = render_target(16, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    buf = buffer(D3D12_HEAP_TYPE_DEFAULT, 0x1000, 0, D3D12_RESOURCE_STATE_COPY_DEST);
    if (!ms || !single || !buf)
    {
        report(name, 0, "setup failed");
        return;
    }
    ID3D12Device5_CreateRenderTargetView(device, ms, NULL, rtv(1));
    rtd.cpuDescriptor = rtv(1);
    rtd.BeginningAccess.Type = D3D12_RENDER_PASS_BEGINNING_ACCESS_TYPE_CLEAR;
    rtd.BeginningAccess.Clear.ClearValue.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rtd.BeginningAccess.Clear.ClearValue.Color[0] = 0.0f;
    rtd.BeginningAccess.Clear.ClearValue.Color[1] = 0.0f;
    rtd.BeginningAccess.Clear.ClearValue.Color[2] = 1.0f;
    rtd.BeginningAccess.Clear.ClearValue.Color[3] = 1.0f;
    rtd.EndingAccess.Type = D3D12_RENDER_PASS_ENDING_ACCESS_TYPE_PRESERVE;
    ID3D12GraphicsCommandList4_BeginRenderPass(list, 1, &rtd, NULL, D3D12_RENDER_PASS_FLAG_NONE);
    ID3D12GraphicsCommandList4_EndRenderPass(list);
    b.Transition.pResource = ms;
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_RESOLVE_SOURCE;
    ID3D12GraphicsCommandList4_ResourceBarrier(list, 1, &b);
    b.Transition.pResource = single;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_RESOLVE_DEST;
    ID3D12GraphicsCommandList4_ResourceBarrier(list, 1, &b);
    ID3D12GraphicsCommandList4_ResolveSubresource(list, single, 0, ms, 0, DXGI_FORMAT_R8G8B8A8_UNORM);
    b.Transition.StateBefore = D3D12_RESOURCE_STATE_RESOLVE_DEST;
    b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    ID3D12GraphicsCommandList4_ResourceBarrier(list, 1, &b);
    copy_rt(single, 16);

    writes[0].Dest = ID3D12Resource_GetGPUVirtualAddress(buf) + 8;
    writes[0].Value = 0x12345678;
    writes[1].Dest = ID3D12Resource_GetGPUVirtualAddress(buf) + 100;
    writes[1].Value = 0xcafe;
    ID3D12GraphicsCommandList4_WriteBufferImmediate(list, 2, writes, NULL);
    ID3D12GraphicsCommandList4_CopyBufferRegion(list, readback, 4096, buf, 0, 128);
    submit_and_wait();
    p = map_readback();
    sprintf(detail, "resolved %08x %08x, immediate %#x %#x", p[0], p[15 * 64 + 15], p[1024 + 2], p[1024 + 25]);
    report(name, p[0] == 0xffff0000 && p[15 * 64 + 15] == 0xffff0000 && p[1024 + 2] == 0x12345678
            && p[1024 + 25] == 0xcafe, detail);
    ID3D12Resource_Unmap(readback, 0, NULL);
    ID3D12Resource_Release(ms);
    ID3D12Resource_Release(single);
    ID3D12Resource_Release(buf);
}

/* SetEventOnMultipleFenceCompletion, any and all */
static void test_fences(void)
{
    const char *name = "multi-fence";
    ID3D12Fence *fences[2];
    UINT64 values[2] = {5, 7};
    HANDLE event = CreateEventA(NULL, FALSE, FALSE, NULL);
    DWORD any_early, any, all_early, all;

    ID3D12Device5_CreateFence(device, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fences[0]);
    ID3D12Device5_CreateFence(device, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fences[1]);
    ID3D12Device5_SetEventOnMultipleFenceCompletion(device, fences, values, 2, D3D12_MULTIPLE_FENCE_WAIT_FLAG_ANY,
            event);
    any_early = WaitForSingleObject(event, 100);
    ID3D12CommandQueue_Signal(queue, fences[1], 7);
    any = WaitForSingleObject(event, 2000);
    ID3D12Device5_SetEventOnMultipleFenceCompletion(device, fences, values, 2, D3D12_MULTIPLE_FENCE_WAIT_FLAG_ALL,
            event);
    all_early = WaitForSingleObject(event, 100);
    ID3D12Fence_Signal(fences[0], 5);
    all = WaitForSingleObject(event, 2000);
    sprintf(detail, "any %lu->%lu, all %lu->%lu (want 258->0)", any_early, any, all_early, all);
    report(name, any_early == WAIT_TIMEOUT && !any && all_early == WAIT_TIMEOUT && !all, detail);
    ID3D12Fence_Release(fences[0]);
    ID3D12Fence_Release(fences[1]);
    CloseHandle(event);
}

int main(void)
{
    D3D12_COMMAND_QUEUE_DESC queue_desc = {D3D12_COMMAND_LIST_TYPE_DIRECT};
    D3D12_DESCRIPTOR_HEAP_DESC rtv_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 4};
    HMODULE comp;
    HRESULT hr;

    if (!(comp = LoadLibraryA("d3dcompiler_47.dll")) || !(D3DCompileF = (compile_fn)GetProcAddress(comp, "D3DCompile")))
        return 1;
    if (FAILED(hr = D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device5, (void **)&device)))
    {
        printf("D3D12CreateDevice(ID3D12Device5) hr %#lx\n", hr);
        return 1;
    }
    ID3D12Device5_CreateCommandQueue(device, &queue_desc, &IID_ID3D12CommandQueue, (void **)&queue);
    ID3D12Device5_CreateCommandAllocator(device, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator,
            (void **)&alloc);
    if (FAILED(hr = ID3D12Device5_CreateCommandList(device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, NULL,
            &IID_ID3D12GraphicsCommandList4, (void **)&list)))
    {
        printf("CreateCommandList(ID3D12GraphicsCommandList4) hr %#lx\n", hr);
        return 1;
    }
    ID3D12Device5_CreateFence(device, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fence);
    if (FAILED(hr = create_root_signature()))
    {
        printf("root signature hr %#lx\n", hr);
        return 1;
    }
    ID3D12Device5_CreateDescriptorHeap(device, &rtv_desc, &IID_ID3D12DescriptorHeap, (void **)&rtv_heap);
    readback = buffer(D3D12_HEAP_TYPE_READBACK, 0x10000, 0, D3D12_RESOURCE_STATE_COPY_DEST);

    test_interfaces();
    test_streams();
    test_passes();
    test_fences();

    printf("RESULT %s (%d failures)\n", failures ? "FAIL" : "ok", failures);
    return failures;
}
