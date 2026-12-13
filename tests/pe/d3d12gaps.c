/* D3D12 test of less common features: heaps and placed resources, texture
 * views, UAV clears, ExecuteIndirect and queries. Each case is checked on
 * the CPU. BARRIQUE_D3D12=metal for the Metal backend.
 *
 *   aarch64-w64-mingw32-clang -O2 d3d12gaps.c -o d3d12gaps.exe -ld3d12
 */
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <stdio.h>

typedef HRESULT (WINAPI *compile_fn)(const void *, SIZE_T, const char *, const D3D_SHADER_MACRO *, ID3DInclude *,
        const char *, const char *, UINT, UINT, ID3DBlob **, ID3DBlob **);

static ID3D12Device *device;
static ID3D12CommandQueue *queue;
static ID3D12CommandAllocator *alloc;
static ID3D12GraphicsCommandList *list;
static ID3D12Fence *fence;
static UINT64 fence_value;
static ID3D12RootSignature *rs;
static ID3D12DescriptorHeap *heap, *cpu_heap;
static ID3D12Resource *readback;
static compile_fn D3DCompileF;
static UINT inc;
static int failures;
static char detail[256];

#define SLOTS 8     /* descriptors per test: UAV u0-u3, SRV t0-t3 */

static void report(const char *name, int ok, const char *text)
{
    printf("%-14s %s %s\n", name, ok ? "ok  " : "FAIL", text);
    if (!ok) ++failures;
}

static D3D12_RESOURCE_DESC buffer_desc(UINT64 size, D3D12_RESOURCE_FLAGS flags)
{
    D3D12_RESOURCE_DESC desc = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, size, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
            D3D12_TEXTURE_LAYOUT_ROW_MAJOR, flags};
    return desc;
}

static D3D12_RESOURCE_DESC tex_desc(UINT w, UINT h, UINT16 layers, UINT16 mips, DXGI_FORMAT format,
        D3D12_RESOURCE_FLAGS flags)
{
    D3D12_RESOURCE_DESC desc = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, w, h, layers, mips, format, {1, 0},
            D3D12_TEXTURE_LAYOUT_UNKNOWN, flags};
    return desc;
}

static ID3D12Resource *committed(D3D12_HEAP_TYPE type, const D3D12_RESOURCE_DESC *desc, D3D12_RESOURCE_STATES state)
{
    D3D12_HEAP_PROPERTIES props = {type};
    ID3D12Resource *r = NULL;
    HRESULT hr;

    if (FAILED(hr = ID3D12Device_CreateCommittedResource(device, &props, D3D12_HEAP_FLAG_NONE, desc, state, NULL,
            &IID_ID3D12Resource, (void **)&r)))
        printf("CreateCommittedResource hr %#lx\n", hr);
    return r;
}

static void submit_and_wait(void)
{
    HANDLE event = CreateEventA(NULL, FALSE, FALSE, NULL);

    ID3D12GraphicsCommandList_Close(list);
    ID3D12CommandQueue_ExecuteCommandLists(queue, 1, (ID3D12CommandList **)&list);
    ID3D12CommandQueue_Signal(queue, fence, ++fence_value);
    ID3D12Fence_SetEventOnCompletion(fence, fence_value, event);
    WaitForSingleObject(event, 5000);
    CloseHandle(event);
    ID3D12CommandAllocator_Reset(alloc);
    ID3D12GraphicsCommandList_Reset(list, alloc, NULL);
}

static ID3DBlob *compile(const char *name, const char *src, const char *target)
{
    ID3DBlob *blob = NULL, *err = NULL;

    if (FAILED(D3DCompileF(src, strlen(src), name, NULL, NULL, "main", target, 0, 0, &blob, &err)))
    {
        printf("%s: compile failed %s\n", name, err ? (char *)ID3D10Blob_GetBufferPointer(err) : "");
        return NULL;
    }
    return blob;
}

static ID3D12PipelineState *compute_pipeline(const char *name, const char *src)
{
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc = {0};
    ID3D12PipelineState *pso = NULL;
    ID3DBlob *blob;
    HRESULT hr;

    if (!(blob = compile(name, src, "cs_5_0"))) return NULL;
    desc.pRootSignature = rs;
    desc.CS.pShaderBytecode = ID3D10Blob_GetBufferPointer(blob);
    desc.CS.BytecodeLength = ID3D10Blob_GetBufferSize(blob);
    if (FAILED(hr = ID3D12Device_CreateComputePipelineState(device, &desc, &IID_ID3D12PipelineState, (void **)&pso)))
        printf("%s: CreateComputePipelineState hr %#lx\n", name, hr);
    return pso;
}

/* root signature: 0 = 4 constants b0, 1 = table { UAV u0-u3, SRV t0-t3 } */
static HRESULT create_root_signature(void)
{
    D3D12_DESCRIPTOR_RANGE ranges[2] = {{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 4, 0, 0, 0},
            {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 4, 0, 0, 4}};
    D3D12_ROOT_PARAMETER params[2] = {0};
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
    return ID3D12Device_CreateRootSignature(device, 0, ID3D10Blob_GetBufferPointer(blob),
            ID3D10Blob_GetBufferSize(blob), &IID_ID3D12RootSignature, (void **)&rs);
}

/* descriptor slot of test t: shader-visible and CPU-only copies */
static D3D12_CPU_DESCRIPTOR_HANDLE slot(ID3D12DescriptorHeap *h, UINT t, UINT i)
{
    D3D12_CPU_DESCRIPTOR_HANDLE cpu;

    h->lpVtbl->GetCPUDescriptorHandleForHeapStart(h, &cpu);
    cpu.ptr += (t * SLOTS + i) * inc;
    return cpu;
}

static void uav(UINT t, UINT i, ID3D12Resource *r, const D3D12_UNORDERED_ACCESS_VIEW_DESC *desc)
{
    ID3D12Device_CreateUnorderedAccessView(device, r, NULL, desc, slot(heap, t, i));
    ID3D12Device_CreateUnorderedAccessView(device, r, NULL, desc, slot(cpu_heap, t, i));
}

static void srv(UINT t, UINT i, ID3D12Resource *r, const D3D12_SHADER_RESOURCE_VIEW_DESC *desc)
{
    ID3D12Device_CreateShaderResourceView(device, r, desc, slot(heap, t, 4 + i));
}

static void bind_table(UINT t, ID3D12PipelineState *pso, const UINT32 *constants)
{
    D3D12_GPU_DESCRIPTOR_HANDLE gpu;

    heap->lpVtbl->GetGPUDescriptorHandleForHeapStart(heap, &gpu);
    gpu.ptr += t * SLOTS * inc;
    ID3D12GraphicsCommandList_SetDescriptorHeaps(list, 1, &heap);
    ID3D12GraphicsCommandList_SetComputeRootSignature(list, rs);
    ID3D12GraphicsCommandList_SetPipelineState(list, pso);
    if (constants) ID3D12GraphicsCommandList_SetComputeRoot32BitConstants(list, 0, 4, constants, 0);
    ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(list, 1, gpu);
}

static void uav_barrier(void)
{
    D3D12_RESOURCE_BARRIER b = {D3D12_RESOURCE_BARRIER_TYPE_UAV};
    ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &b);
}

static void copy_texture(ID3D12Resource *tex, UINT sub, DXGI_FORMAT format, UINT w, UINT h)
{
    D3D12_TEXTURE_COPY_LOCATION dst = {readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}, src = {tex};

    src.SubresourceIndex = sub;
    dst.PlacedFootprint.Footprint.Format = format;
    dst.PlacedFootprint.Footprint.Width = w;
    dst.PlacedFootprint.Footprint.Height = h;
    dst.PlacedFootprint.Footprint.Depth = 1;
    dst.PlacedFootprint.Footprint.RowPitch = 256;
    ID3D12GraphicsCommandList_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
}

static UINT32 *map_readback(void)
{
    UINT32 *p;
    ID3D12Resource_Map(readback, 0, NULL, (void **)&p);
    return p;
}

/* 1: placed buffers in an upload and a default heap, placed texture */
static void test_heaps(void)
{
    const char *name = "heaps";
    D3D12_HEAP_DESC hd = {0x40000, {D3D12_HEAP_TYPE_UPLOAD}, 0, D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS};
    D3D12_RESOURCE_DESC bd = buffer_desc(0x1000, 0), td;
    D3D12_RESOURCE_ALLOCATION_INFO info;
    ID3D12Heap *upload_heap, *default_heap, *tex_heap;
    ID3D12Resource *up0, *up1, *def0, *def1, *tex;
    ID3D12PipelineState *pso;
    UINT32 *a, *b, *p, i;
    HRESULT hr;
    int ok;

    if (FAILED(hr = ID3D12Device_CreateHeap(device, &hd, &IID_ID3D12Heap, (void **)&upload_heap)))
    {
        sprintf(detail, "CreateHeap hr %#lx", hr);
        report(name, 0, detail);
        return;
    }
    hd.Properties.Type = D3D12_HEAP_TYPE_DEFAULT;
    ID3D12Device_CreateHeap(device, &hd, &IID_ID3D12Heap, (void **)&default_heap);
    ID3D12Device_CreatePlacedResource(device, upload_heap, 0, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
            &IID_ID3D12Resource, (void **)&up0);
    ID3D12Device_CreatePlacedResource(device, upload_heap, 0x10000, &bd, D3D12_RESOURCE_STATE_GENERIC_READ, NULL,
            &IID_ID3D12Resource, (void **)&up1);
    bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    ID3D12Device_CreatePlacedResource(device, default_heap, 0x10000, &bd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            NULL, &IID_ID3D12Resource, (void **)&def0);
    ID3D12Device_CreatePlacedResource(device, default_heap, 0x20000, &bd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            NULL, &IID_ID3D12Resource, (void **)&def1);
    if (!up0 || !up1 || !def0 || !def1)
    {
        report(name, 0, "CreatePlacedResource failed");
        return;
    }
    ID3D12Resource_Map(up0, 0, NULL, (void **)&a);
    ID3D12Resource_Map(up1, 0, NULL, (void **)&b);
    for (i = 0; i < 1024; ++i)
    {
        a[i] = i;
        b[i] = 1000 * i;
    }

    /* placed texture: size from GetResourceAllocationInfo */
    td = tex_desc(64, 64, 1, 1, DXGI_FORMAT_R32_UINT, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    device->lpVtbl->GetResourceAllocationInfo(device, &info, 0, 1, &td);
    hd.SizeInBytes = info.SizeInBytes + 0x10000;
    hd.Flags = D3D12_HEAP_FLAG_ALLOW_ONLY_NON_RT_DS_TEXTURES;
    hd.Alignment = 0;
    ID3D12Device_CreateHeap(device, &hd, &IID_ID3D12Heap, (void **)&tex_heap);
    if (FAILED(hr = ID3D12Device_CreatePlacedResource(device, tex_heap, 0x10000, &td,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL, &IID_ID3D12Resource, (void **)&tex)))
    {
        sprintf(detail, "placed texture hr %#lx, size %#I64x align %#I64x", hr, info.SizeInBytes, info.Alignment);
        report(name, 0, detail);
        return;
    }

    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC u = {DXGI_FORMAT_R32_TYPELESS, D3D12_UAV_DIMENSION_BUFFER};
        D3D12_UNORDERED_ACCESS_VIEW_DESC tu = {DXGI_FORMAT_R32_UINT, D3D12_UAV_DIMENSION_TEXTURE2D};
        D3D12_SHADER_RESOURCE_VIEW_DESC s = {DXGI_FORMAT_R32_TYPELESS, D3D12_SRV_DIMENSION_BUFFER,
                D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};

        u.Buffer.NumElements = 1024;
        u.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        s.Buffer.NumElements = 1024;
        s.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_RAW;
        uav(0, 0, def0, &u);
        uav(0, 1, def1, &u);
        uav(0, 2, tex, &tu);
        srv(0, 0, up0, &s);
        srv(0, 1, up1, &s);
    }
    if (!(pso = compute_pipeline(name, "ByteAddressBuffer a : register(t0);\nByteAddressBuffer b : register(t1);\n"
            "RWByteAddressBuffer o : register(u0);\nRWByteAddressBuffer q : register(u1);\n"
            "RWTexture2D<uint> t : register(u2);\n"
            "[numthreads(64, 1, 1)] void main(uint3 id : SV_DispatchThreadID)\n"
            "{ uint v = a.Load(id.x * 4) + b.Load(id.x * 4); o.Store(id.x * 4, v); q.Store(id.x * 4, v * 2);\n"
            "  t[uint2(id.x % 64, id.x / 64)] = v; }\n")))
    {
        report(name, 0, "no pipeline");
        return;
    }
    bind_table(0, pso, NULL);
    ID3D12GraphicsCommandList_Dispatch(list, 1024 / 64, 1, 1);
    ID3D12GraphicsCommandList_CopyBufferRegion(list, readback, 0, def0, 0, 0x1000);
    ID3D12GraphicsCommandList_CopyBufferRegion(list, readback, 0x1000, def1, 0, 0x1000);
    {
        D3D12_TEXTURE_COPY_LOCATION dst = {readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}, src = {tex};

        dst.PlacedFootprint.Offset = 0x2000;
        dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R32_UINT;
        dst.PlacedFootprint.Footprint.Width = 64;
        dst.PlacedFootprint.Footprint.Height = 16;
        dst.PlacedFootprint.Footprint.Depth = 1;
        dst.PlacedFootprint.Footprint.RowPitch = 256;
        ID3D12GraphicsCommandList_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
    }
    submit_and_wait();
    p = map_readback();
    ok = 1;
    for (i = 0; i < 1024; ++i)
        if (p[i] != 1001 * i || p[0x400 + i] != 2002 * i || p[0x800 + i] != 1001 * i) { ok = 0; break; }
    sprintf(detail, "[7] %u %u %u, tex size %#I64x align %#I64x", p[7], p[0x407], p[0x807],
            info.SizeInBytes, info.Alignment);
    report(name, ok, detail);
    ID3D12Resource_Unmap(readback, 0, NULL);
    ID3D12PipelineState_Release(pso);
    ID3D12Resource_Release(tex);
    ID3D12Resource_Release(up0);
    ID3D12Resource_Release(up1);
    ID3D12Resource_Release(def0);
    ID3D12Resource_Release(def1);
    ID3D12Heap_Release(tex_heap);
    ID3D12Heap_Release(upload_heap);
    ID3D12Heap_Release(default_heap);
}

/* 2: texture views: format cast of a typeless texture, a single mip, an array slice, swizzle */
static void test_views(void)
{
    const char *name = "views";
    D3D12_RESOURCE_DESC td = tex_desc(16, 16, 2, 2, DXGI_FORMAT_R32_TYPELESS,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    D3D12_RESOURCE_DESC cd = tex_desc(4, 4, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    ID3D12Resource *tex, *color, *out;
    ID3D12PipelineState *fill, *read;
    UINT32 *p;
    float *f;
    int ok;

    tex = committed(D3D12_HEAP_TYPE_DEFAULT, &td, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    color = committed(D3D12_HEAP_TYPE_DEFAULT, &cd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    out = committed(D3D12_HEAP_TYPE_DEFAULT, &(D3D12_RESOURCE_DESC){D3D12_RESOURCE_DIMENSION_BUFFER, 0, 256, 1, 1, 1,
            DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS},
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC u = {DXGI_FORMAT_R32_UINT, D3D12_UAV_DIMENSION_TEXTURE2DARRAY};
        D3D12_UNORDERED_ACCESS_VIEW_DESC c = {DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_UAV_DIMENSION_TEXTURE2D};
        D3D12_UNORDERED_ACCESS_VIEW_DESC o = {DXGI_FORMAT_R32_TYPELESS, D3D12_UAV_DIMENSION_BUFFER};
        D3D12_SHADER_RESOURCE_VIEW_DESC s = {DXGI_FORMAT_R32_FLOAT, D3D12_SRV_DIMENSION_TEXTURE2D,
                D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};

        /* u0: mip 1 of both slices, as uint; u1: mip 0 slice 1 */
        u.Texture2DArray.MipSlice = 1;
        u.Texture2DArray.ArraySize = 2;
        uav(1, 0, tex, &u);
        u.Texture2DArray.MipSlice = 0;
        u.Texture2DArray.FirstArraySlice = 1;
        u.Texture2DArray.ArraySize = 1;
        uav(1, 1, tex, &u);
        uav(1, 2, color, &c);
        o.Buffer.NumElements = 64;
        o.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        uav(1, 3, out, &o);
        /* t0: slice 1 as a Texture2D? no: Texture2DArray view of slice 1, mips 1.. as float */
        s.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        s.Texture2DArray.MostDetailedMip = 1;
        s.Texture2DArray.MipLevels = 1;
        s.Texture2DArray.FirstArraySlice = 1;
        s.Texture2DArray.ArraySize = 1;
        srv(1, 0, tex, &s);
        /* t1: slice 1, mip 0 */
        s.Texture2DArray.MostDetailedMip = 0;
        srv(1, 1, tex, &s);
        /* t2: color with b/r swapped and alpha forced to 1 */
        s.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        s.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
        s.Texture2D.MipLevels = 1;
        s.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(2, 1, 0,
                D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_1);
        srv(1, 2, color, &s);
    }
    fill = compute_pipeline("views-fill", "RWTexture2DArray<uint> m1 : register(u0);\n"
            "RWTexture2DArray<uint> s1 : register(u1);\nRWTexture2D<float4> c : register(u2);\n"
            "[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID)\n"
            "{ if (id.x < 8 && id.y < 8) { m1[uint3(id.xy, 0)] = asuint(10.0); m1[uint3(id.xy, 1)] = asuint(2.5); }\n"
            "  s1[uint3(id.xy, 0)] = asuint(-1.0);\n"
            "  if (id.x < 4 && id.y < 4) c[id.xy] = float4(1.0, 0.5, 0.0, 0.0); }\n");
    read = compute_pipeline("views-read", "Texture2DArray<float> m : register(t0);\n"
            "Texture2DArray<float> s : register(t1);\nTexture2D<float4> c : register(t2);\n"
            "RWByteAddressBuffer o : register(u3);\n"
            "[numthreads(1, 1, 1)] void main()\n"
            "{ uint w, h, e, n; m.GetDimensions(0, w, h, e, n);\n"
            "  float4 v = c.Load(int3(1, 1, 0));\n"
            "  o.Store4(0, uint4(asuint(m.Load(int4(3, 3, 0, 0))), asuint(s.Load(int4(5, 5, 0, 0))), w, n));\n"
            "  o.Store4(16, asuint(v)); }\n");
    if (!fill || !read || !tex || !color)
    {
        report(name, 0, "setup failed");
        return;
    }
    bind_table(1, fill, NULL);
    ID3D12GraphicsCommandList_Dispatch(list, 2, 2, 1);
    uav_barrier();
    bind_table(1, read, NULL);
    ID3D12GraphicsCommandList_Dispatch(list, 1, 1, 1);
    ID3D12GraphicsCommandList_CopyBufferRegion(list, readback, 0, out, 0, 32);
    submit_and_wait();
    p = map_readback();
    f = (float *)p;
    sprintf(detail, "mip1 %.2f slice1 %.2f dims %ux%u levels %u, swz %.2f %.2f %.2f %.2f", f[0], f[1], p[2], p[2],
            p[3], f[4], f[5], f[6], f[7]);
    ok = f[0] == 2.5f && f[1] == -1.0f && p[2] == 8 && p[3] == 1
            && f[4] == 0.0f && f[5] > 0.49f && f[5] < 0.51f && f[6] == 1.0f && f[7] == 1.0f;
    report(name, ok, detail);
    ID3D12Resource_Unmap(readback, 0, NULL);
    ID3D12PipelineState_Release(fill);
    ID3D12PipelineState_Release(read);
    ID3D12Resource_Release(tex);
    ID3D12Resource_Release(color);
    ID3D12Resource_Release(out);
}

/* 3: ClearUnorderedAccessViewUint on a raw buffer and a typed buffer, Float on a texture */
static void test_clear(void)
{
    const char *name = "clear-uav";
    D3D12_RESOURCE_DESC bd = buffer_desc(0x1000, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    D3D12_RESOURCE_DESC td = tex_desc(8, 8, 1, 1, DXGI_FORMAT_R16G16B16A16_FLOAT,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    static const UINT values[4] = {0xdeadbeef, 2, 3, 4};
    static const float fvalues[4] = {0.25f, 0.5f, 1.0f, 2.0f};
    D3D12_GPU_DESCRIPTOR_HANDLE gpu;
    ID3D12Resource *raw, *typed, *tex;
    UINT32 *p, i;
    UINT16 *h;
    int ok;

    raw = committed(D3D12_HEAP_TYPE_DEFAULT, &bd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    typed = committed(D3D12_HEAP_TYPE_DEFAULT, &bd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    tex = committed(D3D12_HEAP_TYPE_DEFAULT, &td, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC r = {DXGI_FORMAT_R32_TYPELESS, D3D12_UAV_DIMENSION_BUFFER};
        D3D12_UNORDERED_ACCESS_VIEW_DESC t = {DXGI_FORMAT_R16_UINT, D3D12_UAV_DIMENSION_BUFFER};
        D3D12_UNORDERED_ACCESS_VIEW_DESC x = {DXGI_FORMAT_R16G16B16A16_FLOAT, D3D12_UAV_DIMENSION_TEXTURE2D};

        /* the middle half of the raw buffer */
        r.Buffer.FirstElement = 256;
        r.Buffer.NumElements = 512;
        r.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
        uav(2, 0, raw, &r);
        t.Buffer.NumElements = 2048;
        uav(2, 1, typed, &t);
        uav(2, 2, tex, &x);
    }
    heap->lpVtbl->GetGPUDescriptorHandleForHeapStart(heap, &gpu);
    gpu.ptr += 2 * SLOTS * inc;
    ID3D12GraphicsCommandList_SetDescriptorHeaps(list, 1, &heap);
    ID3D12GraphicsCommandList_ClearUnorderedAccessViewUint(list, gpu, slot(cpu_heap, 2, 0), raw, values, 0, NULL);
    gpu.ptr += inc;
    ID3D12GraphicsCommandList_ClearUnorderedAccessViewUint(list, gpu, slot(cpu_heap, 2, 1), typed, values + 1, 0, NULL);
    gpu.ptr += inc;
    ID3D12GraphicsCommandList_ClearUnorderedAccessViewFloat(list, gpu, slot(cpu_heap, 2, 2), tex, fvalues, 0, NULL);
    /* rects: words 300-309 of the raw buffer (44 into the view), texels (2,2)-(3,2) */
    {
        static const D3D12_RECT raw_rect = {44, 0, 54, 1}, tex_rect = {2, 2, 4, 3};
        static const UINT seven[4] = {7};
        static const float zeros[4];

        ID3D12GraphicsCommandList_ClearUnorderedAccessViewUint(list, gpu, slot(cpu_heap, 2, 2), tex, seven, 0, NULL);
        ID3D12GraphicsCommandList_ClearUnorderedAccessViewFloat(list, gpu, slot(cpu_heap, 2, 2), tex, fvalues, 0, NULL);
        gpu.ptr -= 2 * inc;
        ID3D12GraphicsCommandList_ClearUnorderedAccessViewUint(list, gpu, slot(cpu_heap, 2, 0), raw, seven, 1, &raw_rect);
        gpu.ptr += 2 * inc;
        ID3D12GraphicsCommandList_ClearUnorderedAccessViewFloat(list, gpu, slot(cpu_heap, 2, 2), tex, zeros, 1, &tex_rect);
    }
    ID3D12GraphicsCommandList_CopyBufferRegion(list, readback, 0, raw, 0, 0x1000);
    ID3D12GraphicsCommandList_CopyBufferRegion(list, readback, 0x1000, typed, 0, 0x1000);
    {
        D3D12_TEXTURE_COPY_LOCATION dst = {readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}, src = {tex};

        dst.PlacedFootprint.Offset = 0x2000;
        dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R16G16B16A16_FLOAT;
        dst.PlacedFootprint.Footprint.Width = 8;
        dst.PlacedFootprint.Footprint.Height = 8;
        dst.PlacedFootprint.Footprint.Depth = 1;
        dst.PlacedFootprint.Footprint.RowPitch = 256;
        ID3D12GraphicsCommandList_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
    }
    submit_and_wait();
    p = map_readback();
    ok = 1;
    for (i = 0; i < 1024; ++i)
    {
        UINT want = i >= 300 && i < 310 ? 7 : i >= 256 && i < 768 ? 0xdeadbeef : 0;
        if (p[i] != want) { ok = 0; break; }
    }
    for (i = 0; i < 1024 && ok; ++i) if (p[0x400 + i] != 0x00020002) ok = 0;
    h = (UINT16 *)&p[0x800];
    /* half: 0.25 = 0x3400, 0.5 = 0x3800, 1 = 0x3c00, 2 = 0x4000 */
    if (h[0] != 0x3400 || h[1] != 0x3800 || h[2] != 0x3c00 || h[3] != 0x4000) ok = 0;
    if (h[128 * 7 + 4 * 7] != 0x3400) ok = 0;
    if (h[128 * 2 + 4 * 2] || h[128 * 2 + 4 * 3 + 3] || h[128 * 2 + 4 * 4] != 0x3400 || h[128 * 3 + 4 * 2] != 0x3400) ok = 0;
    sprintf(detail, "raw[255] %#x [256] %#x [300] %#x [310] %#x [768] %#x, typed %#x, tex %04x %04x, rect %04x %04x",
            p[255], p[256], p[300], p[310], p[768], p[0x400], h[0], h[3], h[128 * 2 + 4 * 2], h[128 * 2 + 4 * 4]);
    report(name, ok, detail);
    ID3D12Resource_Unmap(readback, 0, NULL);
    ID3D12Resource_Release(raw);
    ID3D12Resource_Release(typed);
    ID3D12Resource_Release(tex);
}

/* 4: ExecuteIndirect dispatches, with and without a count buffer */
static void test_indirect_dispatch(void)
{
    const char *name = "indirect-cs";
    D3D12_INDIRECT_ARGUMENT_DESC arg = {D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH};
    D3D12_COMMAND_SIGNATURE_DESC sd = {16, 1, &arg};
    D3D12_RESOURCE_DESC bd = buffer_desc(0x1000, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    ID3D12CommandSignature *sig;
    ID3D12Resource *args, *out, *zero;
    ID3D12PipelineState *pso;
    UINT32 *a, *p;
    HRESULT hr;

    if (FAILED(hr = ID3D12Device_CreateCommandSignature(device, &sd, NULL, &IID_ID3D12CommandSignature, (void **)&sig)))
    {
        sprintf(detail, "CreateCommandSignature hr %#lx", hr);
        report(name, 0, detail);
        return;
    }
    args = committed(D3D12_HEAP_TYPE_UPLOAD, &(D3D12_RESOURCE_DESC){D3D12_RESOURCE_DIMENSION_BUFFER, 0, 256, 1, 1, 1,
            DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR}, D3D12_RESOURCE_STATE_GENERIC_READ);
    zero = committed(D3D12_HEAP_TYPE_UPLOAD, &(D3D12_RESOURCE_DESC){D3D12_RESOURCE_DIMENSION_BUFFER, 0, 0x1000, 1, 1, 1,
            DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR}, D3D12_RESOURCE_STATE_GENERIC_READ);
    out = committed(D3D12_HEAP_TYPE_DEFAULT, &bd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    ID3D12Resource_Map(zero, 0, NULL, (void **)&a);
    memset(a, 0, 0x1000);
    ID3D12Resource_Map(args, 0, NULL, (void **)&a);
    /* records of 16 bytes: {x, y, z, pad}; count at 64 */
    a[0] = 2; a[1] = 3; a[2] = 1; a[3] = 0;
    a[4] = 5; a[5] = 1; a[6] = 1; a[7] = 0;
    a[8] = 7; a[9] = 1; a[10] = 1; a[11] = 0;
    a[16] = 2;
    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC u = {DXGI_FORMAT_UNKNOWN, D3D12_UAV_DIMENSION_BUFFER};
        u.Buffer.NumElements = 1024;
        u.Buffer.StructureByteStride = 4;
        uav(3, 0, out, &u);
    }
    if (!(pso = compute_pipeline(name, "cbuffer c : register(b0) { uint4 k; };\nRWStructuredBuffer<uint> o : register(u0);\n"
            "[numthreads(4, 1, 1)] void main(uint3 g : SV_GroupID, uint t : SV_GroupIndex)\n"
            "{ if (!t) InterlockedAdd(o[k.x], 1); }\n")))
    {
        report(name, 0, "no pipeline");
        return;
    }
    ID3D12GraphicsCommandList_CopyBufferRegion(list, out, 0, zero, 0, 0x1000);
    uav_barrier();
    bind_table(3, pso, (const UINT32[4]){0});
    /* no count: 3 records, 6 + 5 + 7 groups */
    ID3D12GraphicsCommandList_ExecuteIndirect(list, sig, 3, args, 0, NULL, 0);
    uav_barrier();
    ID3D12GraphicsCommandList_SetComputeRoot32BitConstants(list, 0, 1, (const UINT32[1]){1}, 0);
    /* count 2 of max 3: 6 + 5 */
    ID3D12GraphicsCommandList_ExecuteIndirect(list, sig, 3, args, 0, args, 64);
    uav_barrier();
    ID3D12GraphicsCommandList_SetComputeRoot32BitConstants(list, 0, 1, (const UINT32[1]){2}, 0);
    /* offset into the arguments, count 2 of max 1: 5 */
    ID3D12GraphicsCommandList_ExecuteIndirect(list, sig, 1, args, 16, args, 64);
    ID3D12GraphicsCommandList_CopyBufferRegion(list, readback, 0, out, 0, 16);
    submit_and_wait();
    p = map_readback();
    sprintf(detail, "groups %u %u %u (want 18 11 5)", p[0], p[1], p[2]);
    report(name, p[0] == 18 && p[1] == 11 && p[2] == 5, detail);
    ID3D12Resource_Unmap(readback, 0, NULL);
    ID3D12PipelineState_Release(pso);
    ID3D12CommandSignature_Release(sig);
    ID3D12Resource_Release(args);
    ID3D12Resource_Release(zero);
    ID3D12Resource_Release(out);
}

/* 5: occlusion queries around a direct and an indirect draw, a timestamp */
static void test_queries(void)
{
    const char *name = "queries";
    static const char vs[] = "float4 main(uint id : SV_VertexID) : SV_Position\n"
            "{ float2 p = float2((id << 1) & 2, id & 2); return float4(p * 2.0 - 1.0, 0.0, 1.0); }\n";
    static const char ps[] = "float4 main() : SV_Target { return float4(1, 0, 0, 1); }\n";
    D3D12_GRAPHICS_PIPELINE_STATE_DESC gd = {0};
    D3D12_QUERY_HEAP_DESC qd = {D3D12_QUERY_HEAP_TYPE_OCCLUSION, 5};
    static const float black[4];
    D3D12_INDIRECT_ARGUMENT_DESC arg = {D3D12_INDIRECT_ARGUMENT_TYPE_DRAW};
    D3D12_COMMAND_SIGNATURE_DESC sd = {16, 1, &arg};
    D3D12_RESOURCE_DESC rd = tex_desc(16, 16, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM,
            D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
    D3D12_VIEWPORT vp = {0, 0, 16, 16, 0, 1};
    D3D12_RECT sc = {0, 0, 16, 16};
    ID3D12QueryHeap *qheap, *theap;
    ID3D12CommandSignature *sig;
    ID3D12DescriptorHeap *rtv_heap;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv;
    ID3D12Resource *rt, *args;
    ID3D12PipelineState *pso;
    ID3DBlob *vsb, *psb;
    UINT64 *q, freq = 0;
    UINT32 *a;
    HRESULT hr;

    if (FAILED(hr = ID3D12Device_CreateQueryHeap(device, &qd, &IID_ID3D12QueryHeap, (void **)&qheap)))
    {
        sprintf(detail, "CreateQueryHeap hr %#lx", hr);
        report(name, 0, detail);
        return;
    }
    qd.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    qd.Count = 2;
    ID3D12Device_CreateQueryHeap(device, &qd, &IID_ID3D12QueryHeap, (void **)&theap);
    ID3D12Device_CreateCommandSignature(device, &sd, NULL, &IID_ID3D12CommandSignature, (void **)&sig);
    rt = committed(D3D12_HEAP_TYPE_DEFAULT, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET);
    args = committed(D3D12_HEAP_TYPE_UPLOAD, &(D3D12_RESOURCE_DESC){D3D12_RESOURCE_DIMENSION_BUFFER, 0, 256, 1, 1, 1,
            DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR}, D3D12_RESOURCE_STATE_GENERIC_READ);
    ID3D12Resource_Map(args, 0, NULL, (void **)&a);
    a[0] = 3; a[1] = 1; a[2] = 0; a[3] = 0;     /* the full-screen triangle */
    a[4] = 3; a[5] = 2; a[6] = 0; a[7] = 0;     /* two instances */
    ID3D12Device_CreateDescriptorHeap(device, &hd, &IID_ID3D12DescriptorHeap, (void **)&rtv_heap);
    rtv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(rtv_heap, &rtv);
    ID3D12Device_CreateRenderTargetView(device, rt, NULL, rtv);

    vsb = compile("queries-vs", vs, "vs_5_0");
    psb = compile("queries-ps", ps, "ps_5_0");
    if (!vsb || !psb || !theap || !sig || !rt) return;
    gd.pRootSignature = rs;
    gd.VS.pShaderBytecode = ID3D10Blob_GetBufferPointer(vsb);
    gd.VS.BytecodeLength = ID3D10Blob_GetBufferSize(vsb);
    gd.PS.pShaderBytecode = ID3D10Blob_GetBufferPointer(psb);
    gd.PS.BytecodeLength = ID3D10Blob_GetBufferSize(psb);
    gd.BlendState.RenderTarget[0].RenderTargetWriteMask = 0xf;
    gd.SampleMask = ~0u;
    gd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    gd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    gd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    gd.NumRenderTargets = 1;
    gd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    gd.SampleDesc.Count = 1;
    if (FAILED(hr = ID3D12Device_CreateGraphicsPipelineState(device, &gd, &IID_ID3D12PipelineState, (void **)&pso)))
    {
        sprintf(detail, "CreateGraphicsPipelineState hr %#lx", hr);
        report(name, 0, detail);
        return;
    }

    ID3D12GraphicsCommandList_EndQuery(list, theap, D3D12_QUERY_TYPE_TIMESTAMP, 0);
    ID3D12GraphicsCommandList_SetGraphicsRootSignature(list, rs);
    ID3D12GraphicsCommandList_SetPipelineState(list, pso);
    ID3D12GraphicsCommandList_OMSetRenderTargets(list, 1, &rtv, FALSE, NULL);
    ID3D12GraphicsCommandList_RSSetViewports(list, 1, &vp);
    ID3D12GraphicsCommandList_RSSetScissorRects(list, 1, &sc);
    ID3D12GraphicsCommandList_IASetPrimitiveTopology(list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    /* 0: one draw, 1: nothing, 2: indirect, two records (1 + 2 instances), 3: half the screen, binary */
    ID3D12GraphicsCommandList_BeginQuery(list, qheap, D3D12_QUERY_TYPE_OCCLUSION, 0);
    ID3D12GraphicsCommandList_DrawInstanced(list, 3, 1, 0, 0);
    ID3D12GraphicsCommandList_EndQuery(list, qheap, D3D12_QUERY_TYPE_OCCLUSION, 0);
    ID3D12GraphicsCommandList_BeginQuery(list, qheap, D3D12_QUERY_TYPE_OCCLUSION, 1);
    ID3D12GraphicsCommandList_EndQuery(list, qheap, D3D12_QUERY_TYPE_OCCLUSION, 1);
    ID3D12GraphicsCommandList_BeginQuery(list, qheap, D3D12_QUERY_TYPE_OCCLUSION, 2);
    ID3D12GraphicsCommandList_ExecuteIndirect(list, sig, 2, args, 0, NULL, 0);
    ID3D12GraphicsCommandList_EndQuery(list, qheap, D3D12_QUERY_TYPE_OCCLUSION, 2);
    sc.right = 8;
    ID3D12GraphicsCommandList_RSSetScissorRects(list, 1, &sc);
    ID3D12GraphicsCommandList_BeginQuery(list, qheap, D3D12_QUERY_TYPE_BINARY_OCCLUSION, 3);
    ID3D12GraphicsCommandList_DrawInstanced(list, 3, 1, 0, 0);
    ID3D12GraphicsCommandList_EndQuery(list, qheap, D3D12_QUERY_TYPE_BINARY_OCCLUSION, 3);
    /* 4: two draws of half the screen with a clear between, which splits the
     * Metal render pass: the samples of both add up */
    ID3D12GraphicsCommandList_BeginQuery(list, qheap, D3D12_QUERY_TYPE_OCCLUSION, 4);
    ID3D12GraphicsCommandList_DrawInstanced(list, 3, 1, 0, 0);
    ID3D12GraphicsCommandList_ClearRenderTargetView(list, rtv, black, 0, NULL);
    ID3D12GraphicsCommandList_DrawInstanced(list, 3, 1, 0, 0);
    ID3D12GraphicsCommandList_EndQuery(list, qheap, D3D12_QUERY_TYPE_OCCLUSION, 4);
    ID3D12GraphicsCommandList_EndQuery(list, theap, D3D12_QUERY_TYPE_TIMESTAMP, 1);
    ID3D12GraphicsCommandList_ResolveQueryData(list, qheap, D3D12_QUERY_TYPE_OCCLUSION, 0, 5, readback, 0);
    ID3D12GraphicsCommandList_ResolveQueryData(list, theap, D3D12_QUERY_TYPE_TIMESTAMP, 0, 2, readback, 64);
    submit_and_wait();
    ID3D12CommandQueue_GetTimestampFrequency(queue, &freq);
    q = (UINT64 *)map_readback();
    sprintf(detail, "samples %I64u %I64u %I64u binary %I64u, timestamps %s (freq %I64u)", q[0], q[1], q[2], q[3],
            q[9] >= q[8] && q[8] ? "ok" : "bad", freq);
    report(name, q[0] == 256 && q[1] == 0 && q[2] == 768 && q[3] == 1 && q[8] && q[9] >= q[8], detail);
    ID3D12Resource_Unmap(readback, 0, NULL);
    sprintf(detail, "samples %I64u, want 256", q[4]);
    report("query across a render pass split", q[4] == 256, detail);

    /* query 0 again without draws: 0, not what the first use counted */
    ID3D12GraphicsCommandList_BeginQuery(list, qheap, D3D12_QUERY_TYPE_OCCLUSION, 0);
    ID3D12GraphicsCommandList_EndQuery(list, qheap, D3D12_QUERY_TYPE_OCCLUSION, 0);
    ID3D12GraphicsCommandList_ResolveQueryData(list, qheap, D3D12_QUERY_TYPE_OCCLUSION, 0, 1, readback, 0);
    submit_and_wait();
    q = (UINT64 *)map_readback();
    sprintf(detail, "samples %I64u, want 0", q[0]);
    report("reused query without draws", !q[0], detail);
    ID3D12Resource_Unmap(readback, 0, NULL);
    /* Unreal Engine's occlusion test: bounding boxes against the depth buffer,
     * no render target, no pixel shader, depth test without writes */
    {
        D3D12_RESOURCE_DESC dd = tex_desc(16, 16, 1, 1, DXGI_FORMAT_D32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
        D3D12_DESCRIPTOR_HEAP_DESC dhd = {D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1};
        D3D12_GRAPHICS_PIPELINE_STATE_DESC od = gd;
        ID3D12DescriptorHeap *dsv_heap;
        D3D12_CPU_DESCRIPTOR_HANDLE dsv;
        ID3D12PipelineState *opso;
        ID3D12Resource *ds;

        ds = committed(D3D12_HEAP_TYPE_DEFAULT, &dd, D3D12_RESOURCE_STATE_DEPTH_WRITE);
        ID3D12Device_CreateDescriptorHeap(device, &dhd, &IID_ID3D12DescriptorHeap, (void **)&dsv_heap);
        dsv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(dsv_heap, &dsv);
        ID3D12Device_CreateDepthStencilView(device, ds, NULL, dsv);
        memset(&od.PS, 0, sizeof(od.PS));
        od.NumRenderTargets = 0;
        od.RTVFormats[0] = DXGI_FORMAT_UNKNOWN;
        od.BlendState.RenderTarget[0].RenderTargetWriteMask = 0;
        od.DSVFormat = DXGI_FORMAT_D32_FLOAT;
        od.DepthStencilState.DepthEnable = TRUE;
        od.DepthStencilState.DepthWriteMask = D3D12_DEPTH_WRITE_MASK_ZERO;
        od.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_GREATER_EQUAL;
        if (FAILED(hr = ID3D12Device_CreateGraphicsPipelineState(device, &od, &IID_ID3D12PipelineState,
                (void **)&opso)))
        {
            sprintf(detail, "CreateGraphicsPipelineState hr %#lx", hr);
            report("depth-only occlusion query", 0, detail);
        }
        else
        {
            sc.right = 16;
            ID3D12GraphicsCommandList_ClearDepthStencilView(list, dsv, D3D12_CLEAR_FLAG_DEPTH, 0.0f, 0, 0, NULL);
            ID3D12GraphicsCommandList_SetGraphicsRootSignature(list, rs);
            ID3D12GraphicsCommandList_SetPipelineState(list, opso);
            ID3D12GraphicsCommandList_OMSetRenderTargets(list, 0, NULL, FALSE, &dsv);
            ID3D12GraphicsCommandList_RSSetViewports(list, 1, &vp);
            ID3D12GraphicsCommandList_RSSetScissorRects(list, 1, &sc);
            ID3D12GraphicsCommandList_IASetPrimitiveTopology(list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
            ID3D12GraphicsCommandList_BeginQuery(list, qheap, D3D12_QUERY_TYPE_OCCLUSION, 0);
            ID3D12GraphicsCommandList_DrawInstanced(list, 3, 1, 0, 0);
            ID3D12GraphicsCommandList_EndQuery(list, qheap, D3D12_QUERY_TYPE_OCCLUSION, 0);
            ID3D12GraphicsCommandList_ResolveQueryData(list, qheap, D3D12_QUERY_TYPE_OCCLUSION, 0, 1, readback, 0);
            submit_and_wait();
            q = (UINT64 *)map_readback();
            sprintf(detail, "samples %I64u, want 256", q[0]);
            report("depth-only occlusion query", q[0] == 256, detail);
            ID3D12Resource_Unmap(readback, 0, NULL);
            ID3D12PipelineState_Release(opso);
        }
        ID3D12DescriptorHeap_Release(dsv_heap);
        ID3D12Resource_Release(ds);
    }
    ID3D12PipelineState_Release(pso);
    ID3D12QueryHeap_Release(qheap);
    ID3D12QueryHeap_Release(theap);
    ID3D12CommandSignature_Release(sig);
    ID3D12DescriptorHeap_Release(rtv_heap);
    ID3D12Resource_Release(rt);
    ID3D12Resource_Release(args);
}

/* 6: ExecuteIndirect changing root constants per record, dispatch and draw */
static void test_indirect_constants(void)
{
    const char *name = "indirect-root";
    static const char vs[] = "float4 main(uint id : SV_VertexID) : SV_Position\n"
            "{ float2 p = float2((id << 1) & 2, id & 2); return float4(p * 2.0 - 1.0, 0.0, 1.0); }\n";
    static const char ps[] = "cbuffer c : register(b0) { float4 k; };\n"
            "float4 main() : SV_Target { return float4(k.x, k.y, k.z, 1); }\n";
    D3D12_INDIRECT_ARGUMENT_DESC cargs[2] = {{D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT},
            {D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH}};
    D3D12_INDIRECT_ARGUMENT_DESC gargs[2] = {{D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT},
            {D3D12_INDIRECT_ARGUMENT_TYPE_DRAW}};
    D3D12_COMMAND_SIGNATURE_DESC csd = {16, 2, cargs}, gsd = {24, 2, gargs};
    D3D12_GRAPHICS_PIPELINE_STATE_DESC gd = {0};
    D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
    D3D12_VIEWPORT vp = {0, 0, 16, 16, 0, 1};
    D3D12_RECT sc = {0, 0, 16, 16};
    D3D12_RESOURCE_DESC rd = tex_desc(16, 16, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM,
            D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    D3D12_RESOURCE_DESC bd = buffer_desc(0x1000, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
    ID3D12CommandSignature *csig, *gsig;
    ID3D12PipelineState *cpso, *gpso;
    ID3D12DescriptorHeap *rtv_heap;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv;
    ID3D12Resource *args, *out, *zero, *rt;
    ID3DBlob *vsb, *psb;
    static const UINT32 half[4] = {0x3f000000, 0, 0, 0}, base[4] = {100, 4, 0, 0};
    UINT32 *a, *p, rgba;
    HRESULT hr;
    int ok;

    cargs[0].Constant.RootParameterIndex = 0;
    cargs[0].Constant.Num32BitValuesToSet = 1;
    gargs[0].Constant.RootParameterIndex = 0;
    gargs[0].Constant.DestOffsetIn32BitValues = 1;
    gargs[0].Constant.Num32BitValuesToSet = 2;
    if (FAILED(hr = ID3D12Device_CreateCommandSignature(device, &csd, rs, &IID_ID3D12CommandSignature, (void **)&csig))
            || FAILED(hr = ID3D12Device_CreateCommandSignature(device, &gsd, rs, &IID_ID3D12CommandSignature,
            (void **)&gsig)))
    {
        sprintf(detail, "CreateCommandSignature hr %#lx", hr);
        report(name, 0, detail);
        return;
    }
    args = committed(D3D12_HEAP_TYPE_UPLOAD, &(D3D12_RESOURCE_DESC){D3D12_RESOURCE_DIMENSION_BUFFER, 0, 256, 1, 1, 1,
            DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR}, D3D12_RESOURCE_STATE_GENERIC_READ);
    zero = committed(D3D12_HEAP_TYPE_UPLOAD, &(D3D12_RESOURCE_DESC){D3D12_RESOURCE_DIMENSION_BUFFER, 0, 0x1000, 1, 1, 1,
            DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR}, D3D12_RESOURCE_STATE_GENERIC_READ);
    out = committed(D3D12_HEAP_TYPE_DEFAULT, &bd, D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    rt = committed(D3D12_HEAP_TYPE_DEFAULT, &rd, D3D12_RESOURCE_STATE_RENDER_TARGET);
    ID3D12Resource_Map(zero, 0, NULL, (void **)&a);
    memset(a, 0, 0x1000);
    ID3D12Resource_Map(args, 0, NULL, (void **)&a);
    /* dispatch records {k.x, x, y, z}; count 2 at 48 */
    a[0] = 0; a[1] = 2; a[2] = 1; a[3] = 1;
    a[4] = 1; a[5] = 3; a[6] = 1; a[7] = 1;
    a[8] = 2; a[9] = 4; a[10] = 1; a[11] = 1;
    a[12] = 2;
    /* draw records at 64: {k.y, k.z, vertices, instances, first vertex, first instance} */
    a[16] = 0x3f800000; a[17] = 0; a[18] = 3; a[19] = 1; a[20] = 0; a[21] = 0;
    a[22] = 0; a[23] = 0x3f800000; a[24] = 3; a[25] = 1; a[26] = 0; a[27] = 0;
    {
        D3D12_UNORDERED_ACCESS_VIEW_DESC u = {DXGI_FORMAT_UNKNOWN, D3D12_UAV_DIMENSION_BUFFER};
        u.Buffer.NumElements = 1024;
        u.Buffer.StructureByteStride = 4;
        uav(4, 0, out, &u);
    }
    cpso = compute_pipeline(name, "cbuffer c : register(b0) { uint4 k; };\nRWStructuredBuffer<uint> o : register(u0);\n"
            "[numthreads(4, 1, 1)] void main(uint t : SV_GroupIndex)\n"
            "{ if (!t) InterlockedAdd(o[k.x + k.y], 1); }\n");
    vsb = compile("indirect-vs", vs, "vs_5_0");
    psb = compile("indirect-ps", ps, "ps_5_0");
    if (!cpso || !vsb || !psb || !rt)
    {
        report(name, 0, "setup failed");
        return;
    }
    gd.pRootSignature = rs;
    gd.VS.pShaderBytecode = ID3D10Blob_GetBufferPointer(vsb);
    gd.VS.BytecodeLength = ID3D10Blob_GetBufferSize(vsb);
    gd.PS.pShaderBytecode = ID3D10Blob_GetBufferPointer(psb);
    gd.PS.BytecodeLength = ID3D10Blob_GetBufferSize(psb);
    gd.BlendState.RenderTarget[0].RenderTargetWriteMask = 0xf;
    gd.SampleMask = ~0u;
    gd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    gd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    gd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    gd.NumRenderTargets = 1;
    gd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    gd.SampleDesc.Count = 1;
    if (FAILED(hr = ID3D12Device_CreateGraphicsPipelineState(device, &gd, &IID_ID3D12PipelineState, (void **)&gpso)))
    {
        sprintf(detail, "CreateGraphicsPipelineState hr %#lx", hr);
        report(name, 0, detail);
        return;
    }
    ID3D12Device_CreateDescriptorHeap(device, &hd, &IID_ID3D12DescriptorHeap, (void **)&rtv_heap);
    rtv_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(rtv_heap, &rtv);
    ID3D12Device_CreateRenderTargetView(device, rt, NULL, rtv);

    ID3D12GraphicsCommandList_CopyBufferRegion(list, out, 0, zero, 0, 0x1000);
    uav_barrier();
    /* k.y = 4 stays from the application's constants */
    bind_table(4, cpso, base);
    ID3D12GraphicsCommandList_ExecuteIndirect(list, csig, 3, args, 0, args, 48);
    ID3D12GraphicsCommandList_CopyBufferRegion(list, readback, 0, out, 0, 32);

    /* k.x = 0.5 from the application, k.y and k.z per record; the second record wins */
    ID3D12GraphicsCommandList_SetGraphicsRootSignature(list, rs);
    ID3D12GraphicsCommandList_SetPipelineState(list, gpso);
    ID3D12GraphicsCommandList_SetGraphicsRoot32BitConstants(list, 0, 4, half, 0);
    ID3D12GraphicsCommandList_OMSetRenderTargets(list, 1, &rtv, FALSE, NULL);
    ID3D12GraphicsCommandList_RSSetViewports(list, 1, &vp);
    ID3D12GraphicsCommandList_RSSetScissorRects(list, 1, &sc);
    ID3D12GraphicsCommandList_IASetPrimitiveTopology(list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ID3D12GraphicsCommandList_ExecuteIndirect(list, gsig, 2, args, 64, NULL, 0);
    {
        D3D12_RESOURCE_BARRIER b = {D3D12_RESOURCE_BARRIER_TYPE_TRANSITION};
        D3D12_TEXTURE_COPY_LOCATION dst = {readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}, src = {rt};

        b.Transition.pResource = rt;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &b);
        dst.PlacedFootprint.Offset = 256;
        dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        dst.PlacedFootprint.Footprint.Width = 16;
        dst.PlacedFootprint.Footprint.Height = 16;
        dst.PlacedFootprint.Footprint.Depth = 1;
        dst.PlacedFootprint.Footprint.RowPitch = 256;
        ID3D12GraphicsCommandList_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
    }
    submit_and_wait();
    p = map_readback();
    rgba = p[64 + 5 * 64 + 5];
    sprintf(detail, "groups %u %u %u %u %u %u (want 0 0 0 0 2 3), pixel %08x (want ffff0080)",
            p[0], p[1], p[2], p[3], p[4], p[5], rgba);
    ok = !p[0] && !p[1] && !p[2] && !p[3] && p[4] == 2 && p[5] == 3 && !p[6]
            && (rgba & 0xffffff00) == 0xffff0000 && (rgba & 0xff) >= 0x7f && (rgba & 0xff) <= 0x80;
    report(name, ok, detail);
    ID3D12Resource_Unmap(readback, 0, NULL);
    ID3D12PipelineState_Release(cpso);
    ID3D12PipelineState_Release(gpso);
    ID3D12CommandSignature_Release(csig);
    ID3D12CommandSignature_Release(gsig);
    ID3D12DescriptorHeap_Release(rtv_heap);
    ID3D12Resource_Release(args);
    ID3D12Resource_Release(zero);
    ID3D12Resource_Release(out);
    ID3D12Resource_Release(rt);
}

/* 7: copies between formats of the same block size: R32G32_UINT texels to the
 * BC1 blocks they hold (Unreal Engine's GPU texture compression), and a 3D
 * texture copy without a box covers all its depth */
static void test_format_copy(void)
{
    D3D12_RESOURCE_DESC desc;
    ID3D12Resource *upload, *src, *dst, *vol_src, *vol_dst;
    D3D12_TEXTURE_COPY_LOCATION from, to;
    UINT32 *p, i, bad = 0;

    upload = committed(D3D12_HEAP_TYPE_UPLOAD, &(D3D12_RESOURCE_DESC){D3D12_RESOURCE_DIMENSION_BUFFER, 0,
            0x1000, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR},
            D3D12_RESOURCE_STATE_GENERIC_READ);
    ID3D12Resource_Map(upload, 0, NULL, (void **)&p);
    for (i = 0; i < 0x400; ++i) p[i] = 0x1000 + i;
    ID3D12Resource_Unmap(upload, 0, NULL);

    desc = tex_desc(2, 2, 1, 1, DXGI_FORMAT_R32G32_UINT, 0);
    src = committed(D3D12_HEAP_TYPE_DEFAULT, &desc, D3D12_RESOURCE_STATE_COPY_DEST);
    desc = tex_desc(8, 8, 1, 1, DXGI_FORMAT_BC1_UNORM, 0);
    dst = committed(D3D12_HEAP_TYPE_DEFAULT, &desc, D3D12_RESOURCE_STATE_COPY_DEST);

    from.pResource = upload;
    from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    from.PlacedFootprint.Offset = 0;
    from.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R32G32_UINT;
    from.PlacedFootprint.Footprint.Width = 2;
    from.PlacedFootprint.Footprint.Height = 2;
    from.PlacedFootprint.Footprint.Depth = 1;
    from.PlacedFootprint.Footprint.RowPitch = 256;
    to.pResource = src;
    to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    to.SubresourceIndex = 0;
    ID3D12GraphicsCommandList_CopyTextureRegion(list, &to, 0, 0, 0, &from, NULL);
    from.pResource = src;
    from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    from.SubresourceIndex = 0;
    to.pResource = dst;
    ID3D12GraphicsCommandList_CopyTextureRegion(list, &to, 0, 0, 0, &from, NULL);
    copy_texture(dst, 0, DXGI_FORMAT_BC1_UNORM, 8, 8);
    submit_and_wait();
    p = map_readback();
    /* two rows of two 8-byte blocks, rows 256 bytes apart */
    for (i = 0; i < 8; ++i)
        if (p[(i / 4) * 64 + i % 4] != 0x1000 + (i / 4) * 64 + i % 4) ++bad;
    sprintf(detail, "%u wrong words, first %#x %#x", bad, p[0], p[1]);
    ID3D12Resource_Unmap(readback, 0, NULL);
    report("copy R32G32_UINT to BC1", !bad, detail);

    desc = tex_desc(4, 4, 4, 1, DXGI_FORMAT_R32_UINT, 0);
    desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
    vol_src = committed(D3D12_HEAP_TYPE_DEFAULT, &desc, D3D12_RESOURCE_STATE_COPY_DEST);
    vol_dst = committed(D3D12_HEAP_TYPE_DEFAULT, &desc, D3D12_RESOURCE_STATE_COPY_DEST);
    from.pResource = upload;
    from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    from.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R32_UINT;
    from.PlacedFootprint.Footprint.Width = 4;
    from.PlacedFootprint.Footprint.Height = 4;
    from.PlacedFootprint.Footprint.Depth = 4;
    from.PlacedFootprint.Footprint.RowPitch = 256;
    to.pResource = vol_src;
    ID3D12GraphicsCommandList_CopyTextureRegion(list, &to, 0, 0, 0, &from, NULL);
    ID3D12GraphicsCommandList_CopyResource(list, vol_dst, vol_src);
    to.pResource = readback;
    to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    to.PlacedFootprint = from.PlacedFootprint;
    from.pResource = vol_dst;
    from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    from.SubresourceIndex = 0;
    ID3D12GraphicsCommandList_CopyTextureRegion(list, &to, 0, 0, 0, &from, NULL);
    submit_and_wait();
    p = map_readback();
    /* the last slice: 4 rows of 256 bytes each, slices 1024 bytes apart */
    sprintf(detail, "slice 3 %#x, want %#x", p[3 * 256], 0x1000 + 3 * 256);
    report("3D CopyResource covers all slices", p[3 * 256] == 0x1000 + 3 * 256, detail);
    ID3D12Resource_Unmap(readback, 0, NULL);

    ID3D12Resource_Release(vol_dst);
    ID3D12Resource_Release(vol_src);
    ID3D12Resource_Release(dst);
    ID3D12Resource_Release(src);
    ID3D12Resource_Release(upload);
}

/* the x86-64 versions of GetCompletedValue() and CopyDescriptorsSimple() */
static void test_fast_methods(void)
{
    D3D12_CPU_DESCRIPTOR_HANDLE src, dst;
    D3D12_CONSTANT_BUFFER_VIEW_DESC cbv;
    ID3D12Fence *f;
    UINT64 a, b, c;
    HANDLE event;
    UINT i;

    ID3D12Device_CreateFence(device, 5, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&f);
    a = ID3D12Fence_GetCompletedValue(f);
    ID3D12Fence_Signal(f, 7);
    b = ID3D12Fence_GetCompletedValue(f);
    event = CreateEventA(NULL, FALSE, FALSE, NULL);
    ID3D12CommandQueue_Signal(queue, f, 9);
    ID3D12Fence_SetEventOnCompletion(f, 9, event);
    WaitForSingleObject(event, 5000);
    c = ID3D12Fence_GetCompletedValue(f);
    sprintf(detail, "%llu %llu %llu, want 5 7 9", (unsigned long long)a, (unsigned long long)b, (unsigned long long)c);
    report("fence completed values", a == 5 && b == 7 && c == 9, detail);
    CloseHandle(event);
    ID3D12Fence_Release(f);

    /* the last descriptors of the CPU heap */
    cpu_heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(cpu_heap, &src);
    src.ptr += (8 * SLOTS - 8) * inc;
    dst.ptr = src.ptr + 4 * inc;
    for (i = 0; i < 4; ++i)
    {
        D3D12_CPU_DESCRIPTOR_HANDLE h = {src.ptr + i * inc};
        cbv.BufferLocation = ID3D12Resource_GetGPUVirtualAddress(readback) + i * 256;
        cbv.SizeInBytes = 256 * (i + 1);
        ID3D12Device_CreateConstantBufferView(device, &cbv, h);
    }
    memset((void *)dst.ptr, 0xcc, 4 * inc);
    ID3D12Device_CopyDescriptorsSimple(device, 3, dst, src, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    i = !memcmp((void *)dst.ptr, (void *)src.ptr, 3 * inc) && ((unsigned char *)dst.ptr)[3 * inc] == 0xcc;
    report("CopyDescriptorsSimple", i, i ? "3 copied, the 4th untouched" : "wrong bytes");
}

static void test_private_data(void)
{
    static const GUID guid = {0x12345678, 0x1234, 0x1234, {1, 2, 3, 4, 5, 6, 7, 8}};
    static const GUID other = {0x87654321, 0x1234, 0x1234, {1, 2, 3, 4, 5, 6, 7, 8}};
    UINT64 value = 0x1122334455667788ull, out = 0;
    UINT size;
    HRESULT hr1, hr2, hr3, hr4, hr5;
    IUnknown *unk = NULL;
    ULONG before, after;

    ID3D12CommandQueue_SetPrivateData(queue, &guid, sizeof(value), &value);
    size = 0;
    hr1 = ID3D12CommandQueue_GetPrivateData(queue, &guid, &size, NULL);
    size = 4;
    hr2 = ID3D12CommandQueue_GetPrivateData(queue, &guid, &size, &out);
    size = sizeof(out);
    hr3 = ID3D12CommandQueue_GetPrivateData(queue, &guid, &size, &out);
    hr4 = ID3D12CommandQueue_GetPrivateData(queue, &other, &size, &out);
    sprintf(detail, "hr %#lx %#lx %#lx %#lx, value %llx", hr1, hr2, hr3, hr4, (unsigned long long)out);
    report("private data", hr1 == S_OK && hr2 == DXGI_ERROR_MORE_DATA && hr3 == S_OK && out == value
            && hr4 == DXGI_ERROR_NOT_FOUND, detail);

    ID3D12CommandQueue_SetPrivateData(queue, &guid, 0, NULL);
    size = sizeof(out);
    hr5 = ID3D12CommandQueue_GetPrivateData(queue, &guid, &size, &out);
    ID3D12Device_AddRef(device);
    before = ID3D12Device_Release(device);
    ID3D12Fence_SetPrivateDataInterface(fence, &other, (IUnknown *)device);
    size = sizeof(unk);
    ID3D12Fence_GetPrivateData(fence, &other, &size, &unk);
    if (unk) IUnknown_Release(unk);
    ID3D12Fence_SetPrivateDataInterface(fence, &other, NULL);
    ID3D12Device_AddRef(device);
    after = ID3D12Device_Release(device);
    sprintf(detail, "removed hr %#lx, interface %p, refcount %lu then %lu", hr5, unk, before, after);
    report("private data removal and interfaces", hr5 == DXGI_ERROR_NOT_FOUND && unk == (IUnknown *)device
            && before == after, detail);
}

int main(void)
{
    D3D12_COMMAND_QUEUE_DESC queue_desc = {D3D12_COMMAND_LIST_TYPE_DIRECT};
    D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 8 * SLOTS,
            D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    HMODULE comp;
    HRESULT hr;

    if (!(comp = LoadLibraryA("d3dcompiler_47.dll")) || !(D3DCompileF = (compile_fn)GetProcAddress(comp, "D3DCompile")))
        return 1;
    if (FAILED(hr = D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&device)))
    {
        printf("D3D12CreateDevice hr %#lx\n", hr);
        return 1;
    }
    ID3D12Device_CreateCommandQueue(device, &queue_desc, &IID_ID3D12CommandQueue, (void **)&queue);
    ID3D12Device_CreateCommandAllocator(device, D3D12_COMMAND_LIST_TYPE_DIRECT, &IID_ID3D12CommandAllocator,
            (void **)&alloc);
    ID3D12Device_CreateCommandList(device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, NULL,
            &IID_ID3D12GraphicsCommandList, (void **)&list);
    ID3D12Device_CreateFence(device, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fence);
    if (FAILED(hr = create_root_signature()))
    {
        printf("root signature hr %#lx\n", hr);
        return 1;
    }
    ID3D12Device_CreateDescriptorHeap(device, &heap_desc, &IID_ID3D12DescriptorHeap, (void **)&heap);
    heap_desc.Flags = 0;
    ID3D12Device_CreateDescriptorHeap(device, &heap_desc, &IID_ID3D12DescriptorHeap, (void **)&cpu_heap);
    inc = ID3D12Device_GetDescriptorHandleIncrementSize(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    readback = committed(D3D12_HEAP_TYPE_READBACK, &(D3D12_RESOURCE_DESC){D3D12_RESOURCE_DIMENSION_BUFFER, 0,
            0x10000, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0}, D3D12_TEXTURE_LAYOUT_ROW_MAJOR},
            D3D12_RESOURCE_STATE_COPY_DEST);

    test_heaps();
    test_views();
    test_clear();
    test_indirect_dispatch();
    test_queries();
    test_indirect_constants();
    test_format_copy();
    test_fast_methods();
    test_private_data();

    printf("RESULT %s (%d failures)\n", failures ? "FAIL" : "ok", failures);
    return failures;
}
