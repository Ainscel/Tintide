#include "render/d3d_renderer.hpp"

#include "core/logger.hpp"

#include <d3dcompiler.h>
#include <dcomp.h>

#include <algorithm>
#include <cstring>
#include <sstream>
#include <string>
#include <vector>

namespace tintide::render {

namespace {

struct alignas(16) TestGradientConstants {
    float time;
    float width;
    float height;
    float pad;
};
static_assert(sizeof(TestGradientConstants) % 16 == 0, "TestGradientConstants must be 16-byte aligned");

// Step 0B test shader: uv.y = 0 at screen bottom edge, uv.y = 1 at taskbar top edge.
// Outputs strict premultiplied alpha: float4(col * alpha, alpha).
constexpr char kStep0BTestHlsl[] = R"HLSL(
cbuffer TestConstants : register(b0) {
    float u_time;
    float u_width;
    float u_height;
    float u_pad;
};

struct VSOut {
    float4 pos : SV_Position;
    float2 uv  : TEXCOORD0;
};

VSOut VSMain(uint vid : SV_VertexID) {
    VSOut o;
    // Clockwise in screen space (+Y down): (-1,-1) -> (-1,+3) -> (+3,-1)
    float2 ndc;
    ndc.x = (vid == 2) ? 3.0f : -1.0f;
    ndc.y = (vid == 1) ? 3.0f : -1.0f;
    o.pos = float4(ndc, 0.0f, 1.0f);
    // NDC y = -1 (bottom) -> uv.y = 0.0; NDC y = +1 (top) -> uv.y = 1.0
    o.uv = ndc * 0.5f + 0.5f;
    return o;
}

float4 PSMain(VSOut i) : SV_Target {
    float x = saturate(i.uv.x);
    float y = saturate(i.uv.y);

    float wave = 0.09f * sin(x * 6.283185f * 1.4f - u_time * 0.85f)
               + 0.05f * sin(x * 6.283185f * 2.7f - u_time * 0.52f + 1.4f);

    float surfY = 0.62f + wave;
    float sLow = max(0.0f, surfY - 0.28f);
    float sHigh = max(sLow + 0.05f, surfY + 0.08f);
    float surfaceMask = 1.0f - smoothstep(sLow, sHigh, y);

    float3 deepBlue = float3(0.18f, 0.36f, 0.58f);
    float3 skyMist  = float3(0.46f, 0.72f, 0.88f);
    float3 warmGlow = float3(0.88f, 0.69f, 0.64f);

    float ribbon = 0.5f + 0.5f * sin(x * 8.0f - u_time * 0.65f + y * 3.0f);
    float3 col = lerp(deepBlue, skyMist, saturate(0.25f + 0.55f * x + 0.25f * ribbon));
    col = lerp(col, warmGlow, 0.28f * (0.5f + 0.5f * sin(x * 4.5f - u_time * 0.42f + 2.1f)));

    float alpha = saturate(surfaceMask * 0.78f);
    return float4(col * alpha, alpha);
}
)HLSL";

} // namespace

bool D3DRenderer::Initialize(std::uint32_t widthPx, std::uint32_t heightPx) {
    LogInfo("D3DRenderer", "Initializing D3D11 renderer (" + std::to_string(widthPx) + "x" + std::to_string(heightPx) + ").");

    if (!CreateDeviceAndFactory()) {
        return false;
    }
    if (!CompileTestShaders()) {
        return false;
    }
    if (!CreateSurfaceAndSwapChain(widthPx, heightPx)) {
        return false;
    }
    FlushDebugMessages();
    return true;
}

bool D3DRenderer::CreateDeviceAndFactory() {
    const D3D_FEATURE_LEVEL featureLevels[] = {
        D3D_FEATURE_LEVEL_11_1,
        D3D_FEATURE_LEVEL_11_0
    };
    D3D_FEATURE_LEVEL achievedLevel = D3D_FEATURE_LEVEL_11_0;

    UINT baseFlags = D3D11_CREATE_DEVICE_BGRA_SUPPORT;
    HRESULT hr = E_FAIL;

#ifdef _DEBUG
    hr = ::D3D11CreateDevice(
        nullptr,
        D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        baseFlags | D3D11_CREATE_DEVICE_DEBUG,
        featureLevels,
        static_cast<UINT>(std::size(featureLevels)),
        D3D11_SDK_VERSION,
        device_.ReleaseAndGetAddressOf(),
        &achievedLevel,
        context_.ReleaseAndGetAddressOf()
    );
    if (hr == DXGI_ERROR_SDK_COMPONENT_MISSING) {
        LogWarn(
            "D3DRenderer",
            "D3D11_CREATE_DEVICE_DEBUG unavailable (DXGI_ERROR_SDK_COMPONENT_MISSING / Graphics Tools not installed); retrying without Debug Layer."
        );
        hr = ::D3D11CreateDevice(
            nullptr,
            D3D_DRIVER_TYPE_HARDWARE,
            nullptr,
            baseFlags,
            featureLevels,
            static_cast<UINT>(std::size(featureLevels)),
            D3D11_SDK_VERSION,
            device_.ReleaseAndGetAddressOf(),
            &achievedLevel,
            context_.ReleaseAndGetAddressOf()
        );
    } else if (SUCCEEDED(hr)) {
        LogInfo("D3DRenderer", "D3D11 device created WITH Debug Layer enabled.");
    }
#else
    hr = ::D3D11CreateDevice(
        nullptr,
        D3D_DRIVER_TYPE_HARDWARE,
        nullptr,
        baseFlags,
        featureLevels,
        static_cast<UINT>(std::size(featureLevels)),
        D3D11_SDK_VERSION,
        device_.ReleaseAndGetAddressOf(),
        &achievedLevel,
        context_.ReleaseAndGetAddressOf()
    );
#endif

    if (FAILED(hr)) {
        LogError("D3DRenderer", "D3D11CreateDevice failed: " + Logger::FormatHResult(hr));
        return false;
    }

    if (SUCCEEDED(device_.As(&infoQueue_)) && infoQueue_) {
        infoQueue_->SetMuteDebugOutput(FALSE);
        LogInfo("D3DRenderer", "ID3D11InfoQueue attached for diagnostic logging.");
    }

    Microsoft::WRL::ComPtr<IDXGIDevice> dxgiDevice;
    hr = device_.As(&dxgiDevice);
    if (FAILED(hr)) {
        LogError("D3DRenderer", "QueryInterface(IDXGIDevice) failed: " + Logger::FormatHResult(hr));
        return false;
    }

    Microsoft::WRL::ComPtr<IDXGIAdapter> adapter;
    hr = dxgiDevice->GetAdapter(adapter.GetAddressOf());
    if (FAILED(hr)) {
        LogError("D3DRenderer", "IDXGIDevice::GetAdapter failed: " + Logger::FormatHResult(hr));
        return false;
    }

    hr = adapter->GetParent(IID_PPV_ARGS(factoryMedia_.ReleaseAndGetAddressOf()));
    if (FAILED(hr)) {
        LogError("D3DRenderer", "IDXGIAdapter::GetParent(IDXGIFactoryMedia) failed: " + Logger::FormatHResult(hr));
        return false;
    }

    LogInfo("D3DRenderer", "D3D11 device & IDXGIFactoryMedia ready.");
    return true;
}

bool D3DRenderer::CompileTestShaders() {
    UINT compileFlags = D3DCOMPILE_ENABLE_STRICTNESS;
#ifdef _DEBUG
    compileFlags |= D3DCOMPILE_DEBUG | D3DCOMPILE_SKIP_OPTIMIZATION;
#else
    compileFlags |= D3DCOMPILE_OPTIMIZATION_LEVEL3;
#endif

    Microsoft::WRL::ComPtr<ID3DBlob> vsBlob;
    Microsoft::WRL::ComPtr<ID3DBlob> errBlob;
    HRESULT hr = ::D3DCompile(
        kStep0BTestHlsl,
        std::strlen(kStep0BTestHlsl),
        "Step0BTest.hlsl",
        nullptr,
        nullptr,
        "VSMain",
        "vs_5_0",
        compileFlags,
        0,
        vsBlob.GetAddressOf(),
        errBlob.GetAddressOf()
    );
    if (FAILED(hr)) {
        const std::string errText = errBlob
            ? std::string(static_cast<const char*>(errBlob->GetBufferPointer()), errBlob->GetBufferSize())
            : "(no error blob)";
        LogError("D3DRenderer", "VSMain compile failed: " + Logger::FormatHResult(hr) + "\n" + errText);
        return false;
    }

    hr = device_->CreateVertexShader(
        vsBlob->GetBufferPointer(),
        vsBlob->GetBufferSize(),
        nullptr,
        vertexShader_.ReleaseAndGetAddressOf()
    );
    if (FAILED(hr)) {
        LogError("D3DRenderer", "CreateVertexShader failed: " + Logger::FormatHResult(hr));
        return false;
    }

    Microsoft::WRL::ComPtr<ID3DBlob> psBlob;
    errBlob.Reset();
    hr = ::D3DCompile(
        kStep0BTestHlsl,
        std::strlen(kStep0BTestHlsl),
        "Step0BTest.hlsl",
        nullptr,
        nullptr,
        "PSMain",
        "ps_5_0",
        compileFlags,
        0,
        psBlob.GetAddressOf(),
        errBlob.GetAddressOf()
    );
    if (FAILED(hr)) {
        const std::string errText = errBlob
            ? std::string(static_cast<const char*>(errBlob->GetBufferPointer()), errBlob->GetBufferSize())
            : "(no error blob)";
        LogError("D3DRenderer", "PSMain compile failed: " + Logger::FormatHResult(hr) + "\n" + errText);
        return false;
    }

    hr = device_->CreatePixelShader(
        psBlob->GetBufferPointer(),
        psBlob->GetBufferSize(),
        nullptr,
        testPixelShader_.ReleaseAndGetAddressOf()
    );
    if (FAILED(hr)) {
        LogError("D3DRenderer", "CreatePixelShader failed: " + Logger::FormatHResult(hr));
        return false;
    }

    D3D11_BUFFER_DESC cbDesc{};
    cbDesc.ByteWidth = sizeof(TestGradientConstants);
    cbDesc.Usage = D3D11_USAGE_DYNAMIC;
    cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

    hr = device_->CreateBuffer(&cbDesc, nullptr, testConstantBuffer_.ReleaseAndGetAddressOf());
    if (FAILED(hr)) {
        LogError("D3DRenderer", "CreateBuffer(TestGradientConstants) failed: " + Logger::FormatHResult(hr));
        return false;
    }

    D3D11_RASTERIZER_DESC rsDesc{};
    rsDesc.FillMode = D3D11_FILL_SOLID;
    rsDesc.CullMode = D3D11_CULL_NONE;
    rsDesc.DepthClipEnable = FALSE;
    hr = device_->CreateRasterizerState(&rsDesc, rasterizerState_.ReleaseAndGetAddressOf());
    if (FAILED(hr)) {
        LogError("D3DRenderer", "CreateRasterizerState(CULL_NONE) failed: " + Logger::FormatHResult(hr));
        return false;
    }

    D3D11_BLEND_DESC bsDesc{};
    bsDesc.RenderTarget[0].BlendEnable = FALSE;
    bsDesc.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
    hr = device_->CreateBlendState(&bsDesc, blendState_.ReleaseAndGetAddressOf());
    if (FAILED(hr)) {
        LogError("D3DRenderer", "CreateBlendState failed: " + Logger::FormatHResult(hr));
        return false;
    }

    LogInfo("D3DRenderer", "Step 0B premultiplied test shaders & pipeline states ready.");
    return true;
}

bool D3DRenderer::CreateSurfaceAndSwapChain(std::uint32_t widthPx, std::uint32_t heightPx) {
    widthPx_ = std::max<std::uint32_t>(1u, widthPx);
    heightPx_ = std::max<std::uint32_t>(1u, heightPx);

    rtv_.Reset();
    swapChain_.Reset();
    surfaceHandle_.Reset();

    const HRESULT hrHandle = ::DCompositionCreateSurfaceHandle(
        COMPOSITIONOBJECT_ALL_ACCESS,
        nullptr,
        surfaceHandle_.Put()
    );
    if (FAILED(hrHandle) || !surfaceHandle_) {
        LogError("D3DRenderer", "DCompositionCreateSurfaceHandle failed: " + Logger::FormatHResult(hrHandle));
        return false;
    }

    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = widthPx_;
    desc.Height = heightPx_;
    desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
    desc.Stereo = FALSE;
    desc.SampleDesc.Count = 1;
    desc.SampleDesc.Quality = 0;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.BufferCount = 2;
    desc.Scaling = DXGI_SCALING_STRETCH;
    desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
    desc.AlphaMode = DXGI_ALPHA_MODE_PREMULTIPLIED;
    desc.Flags = 0;

    const HRESULT hrSc = factoryMedia_->CreateSwapChainForCompositionSurfaceHandle(
        device_.Get(),
        surfaceHandle_.Get(),
        &desc,
        nullptr,
        swapChain_.ReleaseAndGetAddressOf()
    );
    if (FAILED(hrSc)) {
        LogError(
            "D3DRenderer",
            "CreateSwapChainForCompositionSurfaceHandle failed: " + Logger::FormatHResult(hrSc)
        );
        return false;
    }

    if (!CreateRenderTargetView()) {
        return false;
    }

    std::ostringstream oss;
    oss << "Created PREMULTIPLIED cross-process SwapChain " << widthPx_ << "x" << heightPx_
        << " surfaceHandle=0x" << std::hex << reinterpret_cast<std::uintptr_t>(surfaceHandle_.Get());
    LogInfo("D3DRenderer", oss.str());
    return true;
}

bool D3DRenderer::RecreateSurface(std::uint32_t widthPx, std::uint32_t heightPx) {
    LogInfo("D3DRenderer", "Recreating cross-process surface (" + std::to_string(widthPx) + "x" + std::to_string(heightPx) + ").");
    return CreateSurfaceAndSwapChain(widthPx, heightPx);
}

bool D3DRenderer::CreateRenderTargetView() {
    Microsoft::WRL::ComPtr<ID3D11Texture2D> backBuffer;
    HRESULT hr = swapChain_->GetBuffer(0, IID_PPV_ARGS(backBuffer.GetAddressOf()));
    if (FAILED(hr)) {
        LogError("D3DRenderer", "IDXGISwapChain1::GetBuffer(0) failed: " + Logger::FormatHResult(hr));
        return false;
    }

    hr = device_->CreateRenderTargetView(backBuffer.Get(), nullptr, rtv_.ReleaseAndGetAddressOf());
    if (FAILED(hr)) {
        LogError("D3DRenderer", "CreateRenderTargetView failed: " + Logger::FormatHResult(hr));
        return false;
    }
    return true;
}

bool D3DRenderer::Resize(std::uint32_t widthPx, std::uint32_t heightPx) {
    const std::uint32_t targetW = std::max<std::uint32_t>(1u, widthPx);
    const std::uint32_t targetH = std::max<std::uint32_t>(1u, heightPx);
    if (targetW == widthPx_ && targetH == heightPx_) {
        return true;
    }
    if (!swapChain_) {
        return false;
    }

    context_->OMSetRenderTargets(0, nullptr, nullptr);
    rtv_.Reset();

    const HRESULT hr = swapChain_->ResizeBuffers(0, targetW, targetH, DXGI_FORMAT_UNKNOWN, 0);
    if (FAILED(hr)) {
        LogError("D3DRenderer", "IDXGISwapChain1::ResizeBuffers failed: " + Logger::FormatHResult(hr));
        return false;
    }

    widthPx_ = targetW;
    heightPx_ = targetH;
    if (!CreateRenderTargetView()) {
        return false;
    }

    LogInfo("D3DRenderer", "SwapChain resized to " + std::to_string(widthPx_) + "x" + std::to_string(heightPx_) + ".");
    return true;
}

bool D3DRenderer::RenderClearTransparent() {
    if (!IsReady()) {
        return false;
    }
    const float clearColor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    ID3D11RenderTargetView* rtvRaw = rtv_.Get();
    context_->OMSetRenderTargets(1, &rtvRaw, nullptr);
    context_->ClearRenderTargetView(rtvRaw, clearColor);

    const HRESULT hr = swapChain_->Present(0, 0);
    if (FAILED(hr)) {
        LogError("D3DRenderer", "RenderClearTransparent Present failed: " + Logger::FormatHResult(hr));
        return false;
    }
    return true;
}

bool D3DRenderer::RenderTestGradient(float timeSeconds) {
    if (!IsReady()) {
        return false;
    }

    D3D11_MAPPED_SUBRESOURCE mapped{};
    const HRESULT hrMap = context_->Map(testConstantBuffer_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mapped);
    if (FAILED(hrMap)) {
        LogError("D3DRenderer", "Map(testConstantBuffer) failed: " + Logger::FormatHResult(hrMap));
        return false;
    }

    TestGradientConstants cb{};
    cb.time = timeSeconds;
    cb.width = static_cast<float>(widthPx_);
    cb.height = static_cast<float>(heightPx_);
    cb.pad = 0.0f;
    std::memcpy(mapped.pData, &cb, sizeof(cb));
    context_->Unmap(testConstantBuffer_.Get(), 0);

    const float clearColor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    ID3D11RenderTargetView* rtvRaw = rtv_.Get();
    context_->OMSetRenderTargets(1, &rtvRaw, nullptr);
    context_->ClearRenderTargetView(rtvRaw, clearColor);

    D3D11_VIEWPORT vp{};
    vp.TopLeftX = 0.0f;
    vp.TopLeftY = 0.0f;
    vp.Width = static_cast<float>(widthPx_);
    vp.Height = static_cast<float>(heightPx_);
    vp.MinDepth = 0.0f;
    vp.MaxDepth = 1.0f;
    context_->RSSetViewports(1, &vp);

    context_->RSSetState(rasterizerState_.Get());
    context_->OMSetBlendState(blendState_.Get(), nullptr, 0xFFFFFFFFu);
    context_->IASetInputLayout(nullptr);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->VSSetShader(vertexShader_.Get(), nullptr, 0);
    context_->PSSetShader(testPixelShader_.Get(), nullptr, 0);

    ID3D11Buffer* cbRaw = testConstantBuffer_.Get();
    context_->PSSetConstantBuffers(0, 1, &cbRaw);

    context_->Draw(3, 0);

    const HRESULT hrPresent = swapChain_->Present(0, 0);
    if (FAILED(hrPresent)) {
        LogError("D3DRenderer", "SwapChain::Present failed: " + Logger::FormatHResult(hrPresent));
        FlushDebugMessages();
        return false;
    }
    return true;
}

void D3DRenderer::FlushDebugMessages() {
    if (!infoQueue_) {
        return;
    }
    const UINT64 count = infoQueue_->GetNumStoredMessagesAllowedByRetrievalFilter();
    for (UINT64 i = 0; i < count; ++i) {
        SIZE_T msgLen = 0;
        if (FAILED(infoQueue_->GetMessage(i, nullptr, &msgLen)) || msgLen == 0) {
            continue;
        }
        std::vector<std::uint8_t> storage(msgLen);
        auto* msg = reinterpret_cast<D3D11_MESSAGE*>(storage.data());
        if (SUCCEEDED(infoQueue_->GetMessage(i, msg, &msgLen)) && msg->pDescription != nullptr) {
            const std::string text = "[D3D11 Debug] " + std::string(msg->pDescription);
            if (msg->Severity == D3D11_MESSAGE_SEVERITY_CORRUPTION ||
                msg->Severity == D3D11_MESSAGE_SEVERITY_ERROR) {
                LogError("D3DRenderer", text);
            } else if (msg->Severity == D3D11_MESSAGE_SEVERITY_WARNING) {
                LogWarn("D3DRenderer", text);
            } else {
                LogDebug("D3DRenderer", text);
            }
        }
    }
    infoQueue_->ClearStoredMessages();
}

} // namespace tintide::render
