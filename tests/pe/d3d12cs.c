/* D3D12 compute test: several small compute shaders, each checked on the CPU.
 * BARRIQUE_D3D12=metal for the Metal backend.
 *
 *   aarch64-w64-mingw32-clang -O2 d3d12cs.c -o d3d12cs.exe -ld3d12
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
static ID3D12DescriptorHeap *heap;
static compile_fn D3DCompileF;
static int failures;

#define N 256
#define TEX 32

static ID3D12Resource *buffer(D3D12_HEAP_TYPE type, UINT64 size, D3D12_RESOURCE_FLAGS flags, D3D12_RESOURCE_STATES state)
{
    D3D12_HEAP_PROPERTIES heap = {type};
    D3D12_RESOURCE_DESC desc = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, size, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
            D3D12_TEXTURE_LAYOUT_ROW_MAJOR, flags};
    ID3D12Resource *r = NULL;

    ID3D12Device_CreateCommittedResource(device, &heap, D3D12_HEAP_FLAG_NONE, &desc, state, NULL,
            &IID_ID3D12Resource, (void **)&r);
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

static ID3D12PipelineState *pipeline(const char *name, const char *src)
{
    D3D12_COMPUTE_PIPELINE_STATE_DESC desc = {0};
    ID3DBlob *blob = NULL, *err = NULL;
    ID3D12PipelineState *pso = NULL;
    HRESULT hr;

    if (FAILED(hr = D3DCompileF(src, strlen(src), name, NULL, NULL, "main", "cs_5_0", 0, 0, &blob, &err)))
    {
        printf("%s: compile failed %s\n", name, err ? (char *)ID3D10Blob_GetBufferPointer(err) : "");
        return NULL;
    }
    desc.pRootSignature = rs;
    desc.CS.pShaderBytecode = ID3D10Blob_GetBufferPointer(blob);
    desc.CS.BytecodeLength = ID3D10Blob_GetBufferSize(blob);
    if (FAILED(hr = ID3D12Device_CreateComputePipelineState(device, &desc, &IID_ID3D12PipelineState, (void **)&pso)))
        printf("%s: CreateComputePipelineState hr %#lx\n", name, hr);
    return pso;
}

static void report(const char *name, int ok, const char *detail)
{
    printf("%-12s %s %s\n", name, ok ? "ok  " : "FAIL", detail);
    if (!ok) ++failures;
}

/* root signature: 0 = 4 constants b0, 1 = root SRV t0, 2 = root UAV u0, 3 = root UAV u1,
 * 4 = table { UAV u2 (texture), UAV u3 (typed texture R32_FLOAT), SRV t1 (Buffer<uint>),
 * SRV t2 (Buffer<float4> UNORM), UAV u4 (RWBuffer<uint>) } */
static HRESULT create_root_signature(void)
{
    D3D12_DESCRIPTOR_RANGE ranges[3] = {{D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 2, 2, 0, 0},
            {D3D12_DESCRIPTOR_RANGE_TYPE_SRV, 2, 1, 0, 2}, {D3D12_DESCRIPTOR_RANGE_TYPE_UAV, 1, 4, 0, 4}};
    D3D12_ROOT_PARAMETER params[5] = {0};
    D3D12_ROOT_SIGNATURE_DESC desc = {5, params};
    ID3DBlob *blob, *err;
    HRESULT hr;

    params[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    params[0].Constants.Num32BitValues = 4;
    params[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_SRV;
    params[2].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[3].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    params[3].Descriptor.ShaderRegister = 1;
    params[4].ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    params[4].DescriptorTable.NumDescriptorRanges = 3;
    params[4].DescriptorTable.pDescriptorRanges = ranges;
    if (FAILED(hr = D3D12SerializeRootSignature(&desc, D3D_ROOT_SIGNATURE_VERSION_1_0, &blob, &err))) return hr;
    return ID3D12Device_CreateRootSignature(device, 0, ID3D10Blob_GetBufferPointer(blob),
            ID3D10Blob_GetBufferSize(blob), &IID_ID3D12RootSignature, (void **)&rs);
}

static const char common[] =
    "cbuffer c : register(b0) { uint4 k; };\n";

int main(void)
{
    D3D12_COMMAND_QUEUE_DESC queue_desc = {D3D12_COMMAND_LIST_TYPE_DIRECT};
    D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 5,
            D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
    D3D12_HEAP_PROPERTIES default_heap = {D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC tex_desc = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, TEX, TEX, 1, 1,
            DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN,
            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS};
    D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_UAV_DIMENSION_TEXTURE2D};
    D3D12_CPU_DESCRIPTOR_HANDLE cpu;
    D3D12_GPU_DESCRIPTOR_HANDLE gpu;
    ID3D12Resource *input, *zero, *out0, *out1, *readback, *tex, *ftex;
    ID3D12PipelineState *pso;
    UINT32 *data, constants[4] = {3, 7, 0, 0};
    char detail[128];
    HMODULE comp;
    HRESULT hr;
    UINT i, inc;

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
    heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(heap, &cpu);
    heap->lpVtbl->GetGPUDescriptorHandleForHeapStart(heap, &gpu);
    inc = ID3D12Device_GetDescriptorHandleIncrementSize(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);

    input = buffer(D3D12_HEAP_TYPE_UPLOAD, N * 4, 0, D3D12_RESOURCE_STATE_GENERIC_READ);
    ID3D12Resource_Map(input, 0, NULL, (void **)&data);
    for (i = 0; i < N; ++i) data[i] = i * 2 + 1;
    out0 = buffer(D3D12_HEAP_TYPE_DEFAULT, N * 4, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    out1 = buffer(D3D12_HEAP_TYPE_DEFAULT, N * 4, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
    zero = buffer(D3D12_HEAP_TYPE_UPLOAD, N * 4, 0, D3D12_RESOURCE_STATE_GENERIC_READ);
    {
        void *z;
        ID3D12Resource_Map(zero, 0, NULL, &z);
        memset(z, 0, N * 4);
    }
    readback = buffer(D3D12_HEAP_TYPE_READBACK, 0x10000, 0, D3D12_RESOURCE_STATE_COPY_DEST);
    ID3D12Device_CreateCommittedResource(device, &default_heap, D3D12_HEAP_FLAG_NONE, &tex_desc,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL, &IID_ID3D12Resource, (void **)&tex);
    tex_desc.Format = DXGI_FORMAT_R32_FLOAT;
    ID3D12Device_CreateCommittedResource(device, &default_heap, D3D12_HEAP_FLAG_NONE, &tex_desc,
            D3D12_RESOURCE_STATE_UNORDERED_ACCESS, NULL, &IID_ID3D12Resource, (void **)&ftex);
    ID3D12Device_CreateUnorderedAccessView(device, tex, NULL, &uav, cpu);
    uav.Format = DXGI_FORMAT_R32_FLOAT;
    cpu.ptr += inc;
    ID3D12Device_CreateUnorderedAccessView(device, ftex, NULL, &uav, cpu);
    {
        D3D12_SHADER_RESOURCE_VIEW_DESC srv = {DXGI_FORMAT_R32_UINT, D3D12_SRV_DIMENSION_BUFFER,
                D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING};
        D3D12_UNORDERED_ACCESS_VIEW_DESC buav = {DXGI_FORMAT_R32_UINT, D3D12_UAV_DIMENSION_BUFFER};

        srv.Buffer.FirstElement = 16;
        srv.Buffer.NumElements = 64;
        cpu.ptr += inc;
        ID3D12Device_CreateShaderResourceView(device, input, &srv, cpu);
        srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        srv.Buffer.FirstElement = 0;
        srv.Buffer.NumElements = 4;
        cpu.ptr += inc;
        ID3D12Device_CreateShaderResourceView(device, input, &srv, cpu);
        buav.Buffer.FirstElement = 4;
        buav.Buffer.NumElements = 128;
        cpu.ptr += inc;
        ID3D12Device_CreateUnorderedAccessView(device, out0, NULL, &buav, cpu);
    }

#define BEGIN(name, src) \
    if ((pso = pipeline(name, src))) { \
        ID3D12GraphicsCommandList_SetDescriptorHeaps(list, 1, &heap); \
        ID3D12GraphicsCommandList_SetComputeRootSignature(list, rs); \
        ID3D12GraphicsCommandList_SetPipelineState(list, pso); \
        ID3D12GraphicsCommandList_SetComputeRoot32BitConstants(list, 0, 4, constants, 0); \
        ID3D12GraphicsCommandList_SetComputeRootShaderResourceView(list, 1, ID3D12Resource_GetGPUVirtualAddress(input)); \
        ID3D12GraphicsCommandList_SetComputeRootUnorderedAccessView(list, 2, ID3D12Resource_GetGPUVirtualAddress(out0)); \
        ID3D12GraphicsCommandList_SetComputeRootUnorderedAccessView(list, 3, ID3D12Resource_GetGPUVirtualAddress(out1)); \
        ID3D12GraphicsCommandList_SetComputeRootDescriptorTable(list, 4, gpu);
#define END(src_res) \
        ID3D12GraphicsCommandList_CopyBufferRegion(list, readback, 0, src_res, 0, N * 4); \
        submit_and_wait(); \
        ID3D12Resource_Map(readback, 0, NULL, (void **)&data);
#define DONE ID3D12Resource_Unmap(readback, 0, NULL); ID3D12PipelineState_Release(pso); } else report(name, 0, "no pipeline");

    /* 1: typed UAV texture write */
    {
        const char *name = "tex-write";
        BEGIN(name, "RWTexture2D<float4> t : register(u2);\n"
                "[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID)\n"
                "{ t[id.xy] = float4(id.x / 31.0, id.y / 31.0, 0.5, 1.0); }\n")
        {
            D3D12_TEXTURE_COPY_LOCATION dst = {readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}, src = {tex};
            UINT32 *p;

            ID3D12GraphicsCommandList_Dispatch(list, TEX / 8, TEX / 8, 1);
            dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
            dst.PlacedFootprint.Footprint.Width = TEX;
            dst.PlacedFootprint.Footprint.Height = TEX;
            dst.PlacedFootprint.Footprint.Depth = 1;
            dst.PlacedFootprint.Footprint.RowPitch = 256;
            ID3D12GraphicsCommandList_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
            submit_and_wait();
            ID3D12Resource_Map(readback, 0, NULL, (void **)&p);
            sprintf(detail, "(0,0) %08x (31,31) %08x (31,0) %08x", p[0], p[31 * 64 + 31], p[31]);
            report(name, p[0] == 0xff800000 && p[31 * 64 + 31] == 0xff80ffff && p[31] == 0xff8000ff, detail);
        }
        DONE
    }

    /* 2: raw buffers: ByteAddressBuffer load, RWByteAddressBuffer store, root constants */
    {
        const char *name = "raw";
        BEGIN(name, "cbuffer c : register(b0) { uint4 k; };\n"
                "ByteAddressBuffer i : register(t0);\nRWByteAddressBuffer o : register(u0);\n"
                "[numthreads(64, 1, 1)] void main(uint3 id : SV_DispatchThreadID)\n"
                "{ uint2 v = i.Load2((id.x & ~1u) * 4); o.Store(id.x * 4, (id.x & 1 ? v.y : v.x) * k.x + k.y); }\n")
            ID3D12GraphicsCommandList_Dispatch(list, N / 64, 1, 1);
        END(out0)
        {
            int ok = 1;
            for (i = 0; i < N; ++i) if (data[i] != (i * 2 + 1) * 3 + 7) { ok = 0; break; }
            sprintf(detail, "[5] %u (want %u)", data[5], 11 * 3 + 7);
            report(name, ok, detail);
        }
        DONE
    }

    /* 3: structured buffers */
    {
        const char *name = "structured";
        BEGIN(name, "struct s { uint a; float b; };\n"
                "StructuredBuffer<uint2> i : register(t0);\nRWStructuredBuffer<s> o : register(u0);\n"
                "[numthreads(32, 1, 1)] void main(uint3 id : SV_DispatchThreadID)\n"
                "{ s v; v.a = i[id.x].x + i[id.x].y; v.b = (float)id.x * 0.5; o[id.x] = v; }\n")
            ID3D12GraphicsCommandList_Dispatch(list, N / 2 / 32, 1, 1);
        END(out0)
        {
            int ok = 1;
            for (i = 0; i < N / 2; ++i)
                if (data[i * 2] != (i * 4 + 1) + (i * 4 + 3) || ((float *)data)[i * 2 + 1] != i * 0.5f) { ok = 0; break; }
            sprintf(detail, "[3] %u %.1f | %u %u %u %u %u %u %u %u", data[6], ((float *)data)[7],
                    data[0], data[1], data[2], data[3], data[4], data[5], data[64], data[65]);
            report(name, ok, detail);
        }
        DONE
    }

    /* 4: atomics */
    {
        const char *name = "atomics";
        BEGIN(name, "RWStructuredBuffer<uint> o : register(u0);\nRWStructuredBuffer<uint> p : register(u1);\n"
                "[numthreads(64, 1, 1)] void main(uint3 id : SV_DispatchThreadID)\n"
                "{ uint prev; InterlockedAdd(o[0], 1, prev); p[id.x] = prev; InterlockedMax(p[255], id.x); }\n")
            ID3D12GraphicsCommandList_CopyBufferRegion(list, out0, 0, zero, 0, N * 4);
            ID3D12GraphicsCommandList_CopyBufferRegion(list, out1, 0, zero, 0, N * 4);
            ID3D12GraphicsCommandList_Dispatch(list, 2, 1, 1);
        END(out0)
        {
            UINT32 counter = data[0];

            ID3D12Resource_Unmap(readback, 0, NULL);
            ID3D12GraphicsCommandList_CopyBufferRegion(list, readback, 0, out1, 0, N * 4);
            submit_and_wait();
            {
                UINT32 *q, seen[128] = {0};
                int ok = 1;

                ID3D12Resource_Map(readback, 0, NULL, (void **)&q);
                for (i = 0; i < 128; ++i) if (q[i] < 128) seen[q[i]]++; else ok = 0;
                for (i = 0; i < 128; ++i) if (seen[i] != 1) ok = 0;
                sprintf(detail, "counter %u, max %u", counter, q[255]);
                report(name, ok && counter == 128 && q[255] == 127, detail);
            }
        }
        DONE
    }

    /* 5: groupshared + barrier: per-group sum */
    {
        const char *name = "groupshared";
        BEGIN(name, "StructuredBuffer<uint> i : register(t0);\nRWStructuredBuffer<uint> o : register(u0);\n"
                "groupshared uint s[64];\n"
                "[numthreads(64, 1, 1)] void main(uint3 id : SV_DispatchThreadID, uint li : SV_GroupIndex, uint3 g : SV_GroupID)\n"
                "{ s[li] = i[id.x]; GroupMemoryBarrierWithGroupSync();\n"
                "  for (uint w = 32; w; w >>= 1) { if (li < w) s[li] += s[li + w]; GroupMemoryBarrierWithGroupSync(); }\n"
                "  if (!li) o[g.x] = s[0]; }\n")
            ID3D12GraphicsCommandList_Dispatch(list, N / 64, 1, 1);
        END(out0)
        {
            UINT32 want = 0;
            for (i = 64; i < 128; ++i) want += i * 2 + 1;
            sprintf(detail, "group1 %u (want %u)", data[1], want);
            report(name, data[1] == want, detail);
        }
        DONE
    }

    /* 6: typed UAV load + store on R32_FLOAT */
    {
        const char *name = "tex-rw";
        BEGIN(name, "RWTexture2D<float> t : register(u3);\n"
                "[numthreads(8, 8, 1)] void main(uint3 id : SV_DispatchThreadID)\n"
                "{ t[id.xy] = id.x + id.y * 100; DeviceMemoryBarrier(); t[id.xy] = t[id.xy] * 2 + 1; }\n")
        {
            D3D12_TEXTURE_COPY_LOCATION dst = {readback, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT}, src = {ftex};
            float *p;

            ID3D12GraphicsCommandList_Dispatch(list, TEX / 8, TEX / 8, 1);
            dst.PlacedFootprint.Footprint.Format = DXGI_FORMAT_R32_FLOAT;
            dst.PlacedFootprint.Footprint.Width = TEX;
            dst.PlacedFootprint.Footprint.Height = TEX;
            dst.PlacedFootprint.Footprint.Depth = 1;
            dst.PlacedFootprint.Footprint.RowPitch = 256;
            ID3D12GraphicsCommandList_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
            submit_and_wait();
            ID3D12Resource_Map(readback, 0, NULL, (void **)&p);
            sprintf(detail, "(3,2) %.0f (want %d)", p[2 * 64 + 3], (3 + 200) * 2 + 1);
            report(name, p[2 * 64 + 3] == (3 + 200) * 2 + 1, detail);
        }
        DONE
    }

    /* 7: typed buffers: Buffer<uint> at an offset, RWBuffer<uint> store + atomic */
    {
        const char *name = "typed-buf";
        BEGIN(name, "Buffer<uint> t : register(t1);\nRWBuffer<uint> o : register(u4);\n"
                "[numthreads(64, 1, 1)] void main(uint3 id : SV_DispatchThreadID)\n"
                "{ o[id.x] = t[id.x] + 1; InterlockedAdd(o[127], 1); }\n")
            ID3D12GraphicsCommandList_CopyBufferRegion(list, out0, 0, zero, 0, N * 4);
            ID3D12GraphicsCommandList_Dispatch(list, 1, 1, 1);
        END(out0)
        {
            int ok = data[0] == 0 && data[4 + 127] == 64;
            for (i = 0; i < 64; ++i) if (data[4 + i] != 2 * (16 + i) + 2) ok = 0;
            sprintf(detail, "[4] %u (want %u) [131] %u (want 64)", data[4], 34, data[131]);
            report(name, ok, detail);
        }
        DONE
    }

    /* 8: typed buffer with format conversion */
    {
        const char *name = "typed-conv";
        BEGIN(name, "Buffer<float4> t : register(t2);\nRWStructuredBuffer<uint> p : register(u1);\n"
                "[numthreads(4, 1, 1)] void main(uint3 id : SV_DispatchThreadID)\n"
                "{ p[id.x] = (uint)(t[id.x].x * 255.0 + 0.5); }\n")
            ID3D12GraphicsCommandList_Dispatch(list, 1, 1, 1);
        END(out1)
        sprintf(detail, "%u %u %u %u (want 1 3 5 7)", data[0], data[1], data[2], data[3]);
        report(name, data[0] == 1 && data[1] == 3 && data[2] == 5 && data[3] == 7, detail);
        DONE
    }

    printf("RESULT %s (%d failures)\n", failures ? "fail" : "ok", failures);
    return 0;
}
