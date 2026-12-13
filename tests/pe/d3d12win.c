/* D3D12 windowed test: swapchain + rotating triangle over a cycling clear colour
 * for a few seconds; prints frames per second. BARRIQUE_D3D12=metal for Metal.
 *
 *   aarch64-w64-mingw32-clang -O2 d3d12win.c -o d3d12win.exe -ld3d12 -ldxgi
 */
#define COBJMACROS
#define INITGUID
#include <windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <d3dcompiler.h>
#include <math.h>
#include <stdio.h>

#define BUFFERS 3

static const char shader[] =
    "cbuffer c : register(b0) { float4 colour; float4 rot; };\n"
    "struct v { float4 pos : SV_Position; float4 col : COLOR; };\n"
    "v vs(float2 p : POSITION) { v o; o.pos = float4(p.x * rot.x - p.y * rot.y, (p.x * rot.y + p.y * rot.x) * rot.z, 0, 1);"
    " o.col = colour; return o; }\n"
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
    HRESULT hr = f(shader, sizeof(shader) - 1, "win", NULL, NULL, entry, target, 0, 0, &blob, &err);
    if (FAILED(hr)) printf("compile %s: %#lx %s\n", entry, hr, err ? (char *)ID3D10Blob_GetBufferPointer(err) : "");
    return blob;
}

int main(void)
{
    D3D12_HEAP_PROPERTIES upload = {D3D12_HEAP_TYPE_UPLOAD};
    D3D12_RESOURCE_DESC buf_desc = {D3D12_RESOURCE_DIMENSION_BUFFER, 0, 0, 1, 1, 1, DXGI_FORMAT_UNKNOWN, {1, 0},
            D3D12_TEXTURE_LAYOUT_ROW_MAJOR, D3D12_RESOURCE_FLAG_NONE};
    D3D12_INPUT_ELEMENT_DESC layout[] = {{"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0,
            D3D12_INPUT_CLASSIFICATION_PER_VERTEX_DATA, 0}};
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pso_desc = {0};
    D3D12_ROOT_PARAMETER param = {0};
    D3D12_ROOT_SIGNATURE_DESC rs_desc = {0};
    D3D12_COMMAND_QUEUE_DESC queue_desc = {D3D12_COMMAND_LIST_TYPE_DIRECT};
    D3D12_DESCRIPTOR_HEAP_DESC heap_desc = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, BUFFERS};
    DXGI_SWAP_CHAIN_DESC1 sc_desc = {0};
    D3D12_VERTEX_BUFFER_VIEW vbv;
    D3D12_CPU_DESCRIPTOR_HANDLE rtv[BUFFERS], start;
    ID3D12Device *device;
    ID3D12CommandQueue *queue;
    ID3D12CommandAllocator *alloc[BUFFERS];
    ID3D12GraphicsCommandList *list;
    ID3D12RootSignature *rs;
    ID3D12PipelineState *pso;
    ID3D12Resource *vb, *bb[BUFFERS];
    ID3D12DescriptorHeap *heap;
    ID3D12Fence *fence;
    IDXGIFactory2 *factory;
    IDXGISwapChain1 *sc1;
    IDXGISwapChain3 *sc;
    ID3DBlob *vs, *ps, *rs_blob, *err;
    static const float verts[] = {0.0f, 0.6f, 0.52f, -0.3f, -0.52f, -0.3f};
    UINT64 fence_values[BUFFERS] = {0}, next_value = 1;
    LARGE_INTEGER freq, t0, t1;
    compile_fn D3DCompileF;
    HANDLE event;
    HMODULE comp;
    HWND hwnd;
    HRESULT hr;
    void *data;
    UINT i, frames = 0, inc;
    MSG msg;

    if (!(comp = LoadLibraryA("d3dcompiler_47.dll")) || !(D3DCompileF = (compile_fn)GetProcAddress(comp, "D3DCompile")))
        return fail("d3dcompiler", 0);
    if (!(vs = compile(D3DCompileF, "vs", "vs_5_0")) || !(ps = compile(D3DCompileF, "ps", "ps_5_0")))
        return fail("compile", 0);

    hwnd = CreateWindowA("static", "Barrique D3D12 on Metal", WS_OVERLAPPEDWINDOW | WS_VISIBLE,
            100, 100, 800, 500, NULL, NULL, NULL, NULL);
    if (!hwnd) return fail("CreateWindow", GetLastError());

    if (FAILED(hr = D3D12CreateDevice(NULL, D3D_FEATURE_LEVEL_11_0, &IID_ID3D12Device, (void **)&device)))
        return fail("D3D12CreateDevice", hr);
    if (FAILED(hr = ID3D12Device_CreateCommandQueue(device, &queue_desc, &IID_ID3D12CommandQueue, (void **)&queue)))
        return fail("CreateCommandQueue", hr);
    for (i = 0; i < BUFFERS; ++i)
        if (FAILED(hr = ID3D12Device_CreateCommandAllocator(device, D3D12_COMMAND_LIST_TYPE_DIRECT,
                &IID_ID3D12CommandAllocator, (void **)&alloc[i])))
            return fail("CreateCommandAllocator", hr);

    if (FAILED(hr = CreateDXGIFactory2(0, &IID_IDXGIFactory2, (void **)&factory)))
        return fail("CreateDXGIFactory2", hr);
    sc_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    sc_desc.SampleDesc.Count = 1;
    sc_desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sc_desc.BufferCount = BUFFERS;
    sc_desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    if (FAILED(hr = IDXGIFactory2_CreateSwapChainForHwnd(factory, (IUnknown *)queue, hwnd, &sc_desc, NULL, NULL, &sc1)))
        return fail("CreateSwapChainForHwnd", hr);
    if (FAILED(hr = IDXGISwapChain1_QueryInterface(sc1, &IID_IDXGISwapChain3, (void **)&sc)))
        return fail("IDXGISwapChain3", hr);
    IDXGISwapChain3_GetDesc1(sc, &sc_desc);
    printf("swapchain %ux%u\n", sc_desc.Width, sc_desc.Height);

    param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    param.Constants.Num32BitValues = 8;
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
    vbv.BufferLocation = ID3D12Resource_GetGPUVirtualAddress(vb);
    vbv.SizeInBytes = sizeof(verts);
    vbv.StrideInBytes = 8;

    if (FAILED(hr = ID3D12Device_CreateDescriptorHeap(device, &heap_desc, &IID_ID3D12DescriptorHeap, (void **)&heap)))
        return fail("CreateDescriptorHeap", hr);
    heap->lpVtbl->GetCPUDescriptorHandleForHeapStart(heap, &start);
    inc = ID3D12Device_GetDescriptorHandleIncrementSize(device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
    for (i = 0; i < BUFFERS; ++i)
    {
        if (FAILED(hr = IDXGISwapChain3_GetBuffer(sc, i, &IID_ID3D12Resource, (void **)&bb[i])))
            return fail("GetBuffer", hr);
        rtv[i].ptr = start.ptr + i * inc;
        ID3D12Device_CreateRenderTargetView(device, bb[i], NULL, rtv[i]);
    }

    if (FAILED(hr = ID3D12Device_CreateCommandList(device, 0, D3D12_COMMAND_LIST_TYPE_DIRECT, alloc[0], pso,
            &IID_ID3D12GraphicsCommandList, (void **)&list)))
        return fail("CreateCommandList", hr);
    ID3D12GraphicsCommandList_Close(list);
    if (FAILED(hr = ID3D12Device_CreateFence(device, 0, D3D12_FENCE_FLAG_NONE, &IID_ID3D12Fence, (void **)&fence)))
        return fail("CreateFence", hr);
    event = CreateEventA(NULL, FALSE, FALSE, NULL);

    QueryPerformanceFrequency(&freq);
    QueryPerformanceCounter(&t0);
    for (;;)
    {
        UINT idx = IDXGISwapChain3_GetCurrentBackBufferIndex(sc);
        float t, consts[8];
        D3D12_VIEWPORT vp = {0, 0, sc_desc.Width, sc_desc.Height, 0, 1};
        D3D12_RECT rect = {0, 0, sc_desc.Width, sc_desc.Height};
        D3D12_RESOURCE_BARRIER b = {D3D12_RESOURCE_BARRIER_TYPE_TRANSITION};
        float clear[4];

        while (PeekMessageA(&msg, NULL, 0, 0, PM_REMOVE)) DispatchMessageA(&msg);
        QueryPerformanceCounter(&t1);
        t = (float)(t1.QuadPart - t0.QuadPart) / freq.QuadPart;
        if (t > 6.0f || !IsWindow(hwnd)) break;

        if (ID3D12Fence_GetCompletedValue(fence) < fence_values[idx])
        {
            ID3D12Fence_SetEventOnCompletion(fence, fence_values[idx], event);
            WaitForSingleObject(event, INFINITE);
        }
        ID3D12CommandAllocator_Reset(alloc[idx]);
        ID3D12GraphicsCommandList_Reset(list, alloc[idx], pso);

        clear[0] = 0.1f + 0.1f * sinf(t);
        clear[1] = 0.15f;
        clear[2] = 0.3f + 0.2f * sinf(t * 0.7f);
        clear[3] = 1.0f;
        consts[0] = 1.0f; consts[1] = 0.6f + 0.4f * sinf(t * 2); consts[2] = 0.1f; consts[3] = 1.0f;
        consts[4] = cosf(t * 1.5f); consts[5] = sinf(t * 1.5f);
        consts[6] = (float)sc_desc.Width / sc_desc.Height; consts[7] = 0;

        b.Transition.pResource = bb[idx];
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_PRESENT;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
        ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &b);
        ID3D12GraphicsCommandList_ClearRenderTargetView(list, rtv[idx], clear, 0, NULL);
        ID3D12GraphicsCommandList_OMSetRenderTargets(list, 1, &rtv[idx], FALSE, NULL);
        ID3D12GraphicsCommandList_SetGraphicsRootSignature(list, rs);
        ID3D12GraphicsCommandList_SetGraphicsRoot32BitConstants(list, 0, 8, consts, 0);
        ID3D12GraphicsCommandList_RSSetViewports(list, 1, &vp);
        ID3D12GraphicsCommandList_RSSetScissorRects(list, 1, &rect);
        ID3D12GraphicsCommandList_IASetPrimitiveTopology(list, D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        ID3D12GraphicsCommandList_IASetVertexBuffers(list, 0, 1, &vbv);
        ID3D12GraphicsCommandList_DrawInstanced(list, 3, 1, 0, 0);
        b.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
        b.Transition.StateAfter = D3D12_RESOURCE_STATE_PRESENT;
        ID3D12GraphicsCommandList_ResourceBarrier(list, 1, &b);
        ID3D12GraphicsCommandList_Close(list);
        ID3D12CommandQueue_ExecuteCommandLists(queue, 1, (ID3D12CommandList **)&list);
        if (FAILED(hr = IDXGISwapChain3_Present(sc, 1, 0))) return fail("Present", hr);
        fence_values[idx] = next_value;
        ID3D12CommandQueue_Signal(queue, fence, next_value++);
        ++frames;
    }
    QueryPerformanceCounter(&t1);
    printf("frames %u, %.1f fps\n", frames, frames * (double)freq.QuadPart / (t1.QuadPart - t0.QuadPart));
    printf("RESULT %s\n", frames > 60 ? "ok" : "fail");
    return 0;
}
