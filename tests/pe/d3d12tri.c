/* D3D12 offscreen triangle: clear to blue, draw a red triangle with a vertex
 * buffer and a root constant colour, copy to a readback buffer and check pixels.
 * Run with BARRIQUE_D3D12=metal to exercise the Metal backend. Prints RESULT ok.
 *
 *   aarch64-w64-mingw32-clang -O2 d3d12tri.c -o d3d12tri.exe -ld3d12 -ldxgi -lole32
 */
#define COBJMACROS
#define INITGUID

#include <windows.h>
#include <d3d12.h>
#include <d3dcompiler.h>
#include <stdio.h>

#define W 64
#define H 64

static const char shader[] =
    "cbuffer c : register(b0) { float4 colour; };\n"
    "struct v { float4 pos : SV_Position; float4 col : COLOR; };\n"
    "v vs(float2 p : POSITION) { v o; o.pos = float4(p, 0, 1); o.col = colour; return o; }\n"
    "float4 ps(v i) : SV_Target { return i.col; }\n";

typedef HRESULT (WINAPI *compile_fn)(const void *, SIZE_T, const char *, const D3D_SHADER_MACRO *, ID3DInclude *,
        const char *, const char *, UINT, UINT, ID3DBlob **, ID3DBlob **);

static int fail(const char *what, HRESULT hr)
{
    printf("FAIL %s hr %#lx\n", what, hr);
    return 1;
}

static ID3DBlob *compile(compile_fn f, const char *entry, const char *target)
{
    ID3DBlob *blob = NULL, *err = NULL;
    HRESULT hr = f(shader, sizeof(shader) - 1, "tri", NULL, NULL, entry, target, 0, 0, &blob, &err);
    if (FAILED(hr)) printf("compile %s: %#lx %s\n", entry, hr, err ? (char *)ID3D10Blob_GetBufferPointer(err) : "");
    return blob;
}

int main(void)
{
    D3D12_HEAP_PROPERTIES upload = {D3D12_HEAP_TYPE_UPLOAD}, readback = {D3D12_HEAP_TYPE_READBACK}, def = {D3D12_HEAP_TYPE_DEFAULT};
    D3D12_RESOURCE_DESC buf_desc = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, 0, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
            D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    D3D12_RESOURCE_DESC rt_desc = {D3D12_RESOURCE_DIMENSION_TEXTURE2D, 0, W, H, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM,
            {1, 0}, D3D12_TEXTURE_LAYOUT_UNKNOWN, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET};
    D3D12_INPUT_ELEMENT_DESC layout[] = {{"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0,
            D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pso_desc = {0};
    D3D12_ROOT_PARAMETER param = {0};
    D3D12_ROOT_SIGNATURE_DESC rs_desc = {0};
    D3D12_COMMAND_QUEUE_DESC queue_desc = {D3D12_COMMAND_LIST_TYPE_DIRECT};
    D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint;
    D3D12_TEXTURE_COPY_LOCATION dst, src;
    D3D12_VERTEX_BUFFER_VIEW vbv;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv;
    D3D12_VIEWPORT vp = {0, 0, W, H, 0, 1};
    D3D12_RECT sc = {0, 0, W, H};
    ID3D12Device *device;
    ID3D12CommandQueue *queue;
    ID3D12CommandAllocator *alloc;
    ID3D12GraphicsCommandList *list;
    ID3D12RootSignature *rs;
    ID3D12PipelineState *pso;
    ID3D12Resource *vb, *rt, *rb;
    ID3D12DescriptorHeap *heap;
    ID3D12Fence *fence;
    ID3DBlob *vs, *ps, *rs_blob, *err;
    static const float verts[] = {-0.5f, -0.5f, 0.0f, 0.5f, 0.5f, -0.5f};
    static const float blue[] = {0, 0, 1, 1}, red[] = {1, 0, 0, 1};
    UINT64 total, row_size;
    UINT rows, *pixels;
    compile_fn D3DCompileF;
    HANDLE event;
    HMODULE comp;
    HRESULT hr;
    void *data;
    int bad = 0;

    if (!(comp = LoadLibraryA("d3dcompiler_47.dll")) || !(D3DCompileF = (compile_fn)GetProcAddress(comp, "D3DCompile")))
        return fail("d3dcompiler", 0);
    if (!(vs = compile(D3DCompileF, "vs", "vs_5_0")) || !(ps = compile(D3DCompileF, "ps", "ps_5_0")))
        return fail("compile", 0);

    if (FAILED(hr = D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&device)))
        return fail("D3D12CreateDevice", hr);
    if (FAILED(hr = ID3D12Device_CreateCommandQueue(device, &queue_desc, &IID_ID3D12CommandQueue, (void **)&queue)))
        return fail("CreateCommandQueue", hr);
    if (FAILED(hr = ID3D12Device_CreateCommandAllocator(device, D3D12_COMMAND_LIST_TYPE_DIRECT,
            &IID_ID3D12CommandAllocator, (void **)&alloc)))
        return fail("CreateCommandAllocator", hr);

    param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    param.Constants.Num32BitValues = 4;
    param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    rs_desc.NumParameters = 1;
    rs_desc.pParameters = &param;
    rs_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT;
    if (FAILED(hr = D3D12SerializeRootSignature(&rs_desc, D3D_ROOT_SIGNATURE_VERSION_1_0, &rs_blob, &err)))
        return fail("D3D12SerializeRootSignature", hr);
    if (FAILED(hr = ID3D12Device_CreateRootSignature(device, 0, ID3D10Blob_GetBufferPointer(rs_blob),
            ID3D10Blob_GetBufferSize(rs_blob), &IID_ID3D12RootSignature, (void **)&rs)))
        return fail("CreateRootSignature", hr);

    pso_desc.pRootSignature = rs;
    pso_desc.VS.pShaderBytecode = ID3D10Blob_GetBufferPointer(vs);
    pso_desc.VS.BytecodeLength = ID3D10Blob_GetBufferSize(vs);
    pso_desc.PS.pShaderBytecode = ID3D10Blob_GetBufferPointer(ps);
    pso_desc.PS.BytecodeLength = ID3D10Blob_GetBufferSize(ps);
    pso_desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    pso_desc.SampleMask = ~0u;
    pso_desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pso_desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pso_desc.RasterizerState.DepthClipEnable = TRUE;
    pso_desc.InputLayout.pInputElementDescs = layout;
    pso_desc.InputLayout.NumElements = 1;
    pso_desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pso_desc.NumRenderTargets = 1;
    pso_desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pso_desc.SampleDesc.Count = 1;
    if (FAILED(hr = ID3D12Device_CreateGraphicsPipelineState(device, &pso_desc, &IID_ID3D12PipelineState, (void **)&pso)))
        return fail("CreateGraphicsPipelineState", hr);

    buf_desc.Width = sizeof(verts);
    if (FAILED(hr = ID3D12Device_CreateCommittedResource(device, &upload, D3D12_HEAP_FLAG_NONE, &buf_desc,
            D3D12_RESOURCE_STATE_GENERIC_READ, NULL, &IID_ID3D12Resource, (void **)&vb)))
        return fail("CreateCommittedResource vb", hr);
    ID3D12Resource_Map(vb, 0, NULL, &data);
    memcpy(data, verts, sizeof(verts));
    ID3D12Resource_Unmap(vb, 0, NULL);

    if (FAILED(hr = ID3D12Device_CreateCommittedResource(device, &def, D3D12_HEAP_FLAG_NONE, &rt_desc,
            D3D12_RESOURCE_STATE_RENDER_TARGET, NULL, &IID_ID3D12Resource, (void **)&rt)))
        return fail("CreateCommittedResource rt", hr);
    ID3D12Device_GetCopyableFootprints(device, &rt_desc, 0, 1, 0, &footprint, &rows, &row_size, &total);
    buf_desc.Width = total;
    if (FAILED(hr = ID3D12Device_CreateCommittedResource(device, &readback, D3D12_HEAP_FLAG_NONE, &buf_desc,
            D3D12_RESOURCE_STATE_COPY_DEST, NULL, &IID_ID3D12Resource, (void **)&rb)))
        return fail("CreateCommittedResource rb", hr);

    if (FAILED(hr = ID3D12Device_CreateDescriptorHeap(device, &heap_desc, &IID_ID3D12DescriptorHeap, (void **)&heap)))
        return fail("CreateDescriptorHeap", hr);
    heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(heap, &rtv);
    ID3D12Device_CreateRenderTargetView(device, rt, NULL, rtv);

    if (FAILED(hr = ID3D12Device_CreateCommandList(device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc, pso,
            &IID_ID3D12GraphicsCommandList, (void **)&list)))
        return fail("CreateCommandList", hr);

    ID3D12GraphicsCommandList_ClearRenderTargetView(list, rtv, blue, 0, NULL);
    ID3D12GraphicsCommandList_OMSetRenderTargets(list, 1, &rtv, FALSE, NULL);
    ID3D12GraphicsCommandList_SetGraphicsRootSignature(list, rs);
    ID3D12GraphicsCommandList_SetGraphicsRoot32BitConstants(list, 0, 4, red, 0);
    ID3D12GraphicsCommandList_RSSetViewports(list, 1, &vp);
    ID3D12GraphicsCommandList_RSSetScissorRects(list, 1, &sc);
    ID3D12GraphicsCommandList_IASetPrimitiveTopology(list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    vbv.BufferLocation = ID3D12Resource_GetGPUVirtualAddress(vb);
    vbv.SizeInBytes = sizeof(verts);
    vbv.StrideInBytes = 8;
    ID3D12GraphicsCommandList_IASetVertexBuffers(list, 0, 1, &vbv);
    ID3D12GraphicsCommandList_DrawInstanced(list, 3, 1, 0, 0);

    {
        D3D12_RESOURCE_BARRIER b = {D3D12_RESOURCE_BARRIER_TYPE_TRANSITION};
        b.Transition.pResource = rt;
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
        ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &b);
    }
    dst.pResource = rb;
    dst.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    dst.PlacedFootprint = footprint;
    src.pResource = rt;
    src.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    src.SubresourceIndex = 0;
    ID3D12GraphicsCommandList_CopyTextureRegion(list, &dst, 0, 0, 0, &src, NULL);
    ID3D12GraphicsCommandList_Close(list);

    ID3D12CommandQueue_ExecuteCommandLists(queue, 1, (ID3D12CommandList **)&list);
    if (FAILED(hr = ID3D12Device_CreateFence(device, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fence)))
        return fail("CreateFence", hr);
    ID3D12CommandQueue_Signal(queue, fence, 1);
    event = CreateEventA(NULL, FALSE, FALSE, NULL);
    ID3D12Fence_SetEventOnCompletion(fence, 1, event);
    if (WaitForSingleObject(event, 5000)) return fail("fence wait", 0);

    ID3D12Resource_Map(rb, 0, NULL, (void **)&pixels);
    {
        UINT pitch = footprint.Footprint.RowPitch / 4;
        UINT corner = pixels[0], centre = pixels[(H / 2) * pitch + W / 2];
        printf("corner %08x centre %08x\n", corner, centre);
        if (corner != 0xffff0000) { printf("FAIL corner should be blue (ffff0000)\n"); bad = 1; }
        if (centre != 0xff0000ff) { printf("FAIL centre should be red (ff0000ff)\n"); bad = 1; }
    }
    printf("RESULT %s\n", bad ? "fail" : "ok");
    return bad;
}
