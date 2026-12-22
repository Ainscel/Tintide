#include "render/d3d_renderer.hpp"

#include "core/display_recovery.hpp"
#include "core/file_watcher.hpp"
#include "core/logger.hpp"
#include "shaders/river_ps_dxbc.h"
#include "shaders/river_vs_dxbc.h"

#include <d3dcompiler.h>
#include <dcomp.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstring>
#include <iomanip>
#include <sstream>
#include <string>
#include <vector>

namespace tintide::render {

namespace {

// Strict 16-byte-aligned per-layer pigment block (3 x 16B = 48 bytes).
struct alignas(16) PigmentLayerCB {
    float winRgb[3];
    float inProgress;

    float midRgb[3];
    float outProgress;

    float seed;
    float mode;           // 0=Inactive, 1=ActiveRise, 2=ActiveSwap, 3=OutSwap, 4=OutExit
    float enteredViaSwap; // 0.0 or 1.0
    float pad;
};

static_assert(sizeof(PigmentLayerCB) == 48, "PigmentLayerCB must be exactly 48 bytes");
static_assert(sizeof(PigmentLayerCB) % 16 == 0, "PigmentLayerCB must be 16-byte aligned");

// Strict 16-byte-aligned cbuffer contract matching shaders/river.hlsl (57 x 16B = 912 bytes).
struct alignas(16) RiverConstants {
    float maxTide;
    float time;
    float attached;
    float shoreline;

    float mouseX;
    float mouseE;
    float lightTheme;
    float enableTrayClamp;

    float taskbarWidthLogical;
    float taskbarHeightLogical;
    float dualSplitWeight;
    float splitBoundaryX;

    float dualSplitDive;
    float padSplit[3];

    float wpDeep[3];
    float windowColorScale;

    float wpBlue[3];
    float streamSharpness;

    float wpSkyMist[3];
    float slopeFlowFollow;

    float wpLavender[3];
    float shorelineMinPx;

    float wpPeach[3];
    float shorelineMaxPx;

    PigmentLayerCB primaryLayers[kMaxPigmentLayers];
    PigmentLayerCB secondaryLayers[kMaxPigmentLayers];
};

static_assert(sizeof(RiverConstants) == 912, "RiverConstants must be exactly 912 bytes");
static_assert(sizeof(RiverConstants) % 16 == 0, "RiverConstants must be 16-byte aligned");
static_assert(offsetof(RiverConstants, wpDeep) == 64, "RiverConstants::wpDeep offset mismatch");
static_assert(offsetof(RiverConstants, wpPeach) == 128, "RiverConstants::wpPeach offset mismatch");
static_assert(offsetof(RiverConstants, primaryLayers) == 144, "RiverConstants::primaryLayers offset mismatch");
static_assert(offsetof(RiverConstants, secondaryLayers) == 528, "RiverConstants::secondaryLayers offset mismatch");

void CopyRgb(float (&dst)[3], const RgbColor& src) noexcept {
    dst[0] = src.r;
    dst[1] = src.g;
    dst[2] = src.b;
}

void CopyPigmentLayer(PigmentLayerCB& dst, const PigmentLayerState& src) noexcept {
    CopyRgb(dst.winRgb, src.winRgb);
    dst.inProgress = src.inProgress;
    CopyRgb(dst.midRgb, src.midRgb);
    dst.outProgress = src.outProgress;
    dst.seed = src.seed;
    dst.mode = static_cast<float>(static_cast<std::uint8_t>(src.mode));
    dst.enteredViaSwap = src.enteredViaSwap ? 1.0f : 0.0f;
    dst.pad = 0.0f;
}

std::string ExtractBlobString(ID3DBlob* blob) {
    if (blob == nullptr || blob->GetBufferPointer() == nullptr || blob->GetBufferSize() == 0) {
        return {};
    }
    std::string text(static_cast<const char*>(blob->GetBufferPointer()), blob->GetBufferSize());
    while (!text.empty() && (text.back() == '\0' || text.back() == '\r' || text.back() == '\n')) {
        text.pop_back();
    }
    return text;
}

} // namespace

bool D3DRenderer::Initialize(
    std::uint32_t widthPx,
    std::uint32_t heightPx,
    float logicalWidth,
    float logicalHeight,
    const std::filesystem::path& shaderPath
) {
    logicalWidth_ = std::max(1.0f, logicalWidth);
    logicalHeight_ = std::max(1.0f, logicalHeight);

    LogInfo(
        "D3DRenderer",
        "Initializing D3D11 renderer (" + std::to_string(widthPx) + "x" + std::to_string(heightPx) +
            " px, " + std::to_string(static_cast<int>(logicalWidth_)) + "x" +
            std::to_string(static_cast<int>(logicalHeight_)) + " logical)."
    );

    if (!CreateDeviceAndFactory()) {
        return false;
    }
    if (!CreatePipelineResources()) {
        return false;
    }

    bool shaderOk = false;
    std::error_code ec;
    if (!shaderPath.empty() && std::filesystem::exists(shaderPath, ec) && !ec) {
        shaderOk = LoadRiverShaderFromFile(shaderPath);
        if (!shaderOk) {
            LogWarn(
                "D3DRenderer",
                "External river shader override failed; falling back to embedded precompiled DXBC."
            );
        }
    }
    if (!shaderOk) {
        shaderOk = LoadEmbeddedRiverShaders();
    }
    if (!shaderOk) {
        return false;
    }

    if (!CreateSurfaceAndSwapChain(widthPx, heightPx)) {
        return false;
    }
    FlushDebugMessages();
    return true;
}

bool D3DRenderer::HasActiveShaders() const noexcept {
    std::lock_guard<std::mutex> lock(shaderMutex_);
    return vertexShader_ != nullptr && pixelShader_ != nullptr;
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

bool D3DRenderer::CreatePipelineResources() {
    D3D11_BUFFER_DESC cbDesc{};
    cbDesc.ByteWidth = sizeof(RiverConstants);
    cbDesc.Usage = D3D11_USAGE_DYNAMIC;
    cbDesc.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
    cbDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

    HRESULT hr = device_->CreateBuffer(&cbDesc, nullptr, riverConstantBuffer_.ReleaseAndGetAddressOf());
    if (FAILED(hr)) {
        LogError("D3DRenderer", "CreateBuffer(RiverConstants) failed: " + Logger::FormatHResult(hr));
        return false;
    }

    // 64x1 RGBA8 dynamic texture for 1D fluid heightfield (R = localTide, G = localFull, B = localAttach)
    D3D11_TEXTURE2D_DESC texDesc{};
    texDesc.Width = static_cast<UINT>(kTideSampleCount);
    texDesc.Height = 1;
    texDesc.MipLevels = 1;
    texDesc.ArraySize = 1;
    texDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    texDesc.SampleDesc.Count = 1;
    texDesc.SampleDesc.Quality = 0;
    texDesc.Usage = D3D11_USAGE_DYNAMIC;
    texDesc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    texDesc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;

    std::array<std::uint8_t, kTideSampleCount * 4> initBytes{};
    for (std::size_t i = 0; i < kTideSampleCount; ++i) {
        initBytes[i * 4 + 3] = 255;
    }
    D3D11_SUBRESOURCE_DATA initData{};
    initData.pSysMem = initBytes.data();
    initData.SysMemPitch = static_cast<UINT>(initBytes.size());

    hr = device_->CreateTexture2D(&texDesc, &initData, tideTexture_.ReleaseAndGetAddressOf());
    if (FAILED(hr)) {
        LogError("D3DRenderer", "CreateTexture2D(64x1 tide heightfield) failed: " + Logger::FormatHResult(hr));
        return false;
    }

    D3D11_SHADER_RESOURCE_VIEW_DESC srvDesc{};
    srvDesc.Format = texDesc.Format;
    srvDesc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
    srvDesc.Texture2D.MostDetailedMip = 0;
    srvDesc.Texture2D.MipLevels = 1;

    hr = device_->CreateShaderResourceView(tideTexture_.Get(), &srvDesc, tideSrv_.ReleaseAndGetAddressOf());
    if (FAILED(hr)) {
        LogError("D3DRenderer", "CreateShaderResourceView(tideTexture) failed: " + Logger::FormatHResult(hr));
        return false;
    }

    D3D11_SAMPLER_DESC sampDesc{};
    sampDesc.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sampDesc.AddressU = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.AddressV = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sampDesc.ComparisonFunc = D3D11_COMPARISON_NEVER;
    sampDesc.MinLOD = 0.0f;
    sampDesc.MaxLOD = D3D11_FLOAT32_MAX;

    hr = device_->CreateSamplerState(&sampDesc, linearClampSampler_.ReleaseAndGetAddressOf());
    if (FAILED(hr)) {
        LogError("D3DRenderer", "CreateSamplerState(linear clamp) failed: " + Logger::FormatHResult(hr));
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

    LogInfo("D3DRenderer", "River pipeline resources ready (416B cbuffer + 64x1 RGBA8 tide texture + linear clamp sampler).");
    return true;
}

bool D3DRenderer::LoadEmbeddedRiverShaders() {
    if (!device_) {
        LogError("D3DRenderer", "LoadEmbeddedRiverShaders called before D3D11 device initialization.");
        return false;
    }

    const auto startTime = std::chrono::steady_clock::now();

    Microsoft::WRL::ComPtr<ID3D11VertexShader> newVs;
    HRESULT hr = device_->CreateVertexShader(
        g_riverVsDxbc,
        sizeof(g_riverVsDxbc),
        nullptr,
        newVs.GetAddressOf()
    );
    if (FAILED(hr)) {
        LogError("D3DRenderer", "CreateVertexShader(embedded DXBC) failed: " + Logger::FormatHResult(hr));
        return false;
    }

    Microsoft::WRL::ComPtr<ID3D11PixelShader> newPs;
    hr = device_->CreatePixelShader(
        g_riverPsDxbc,
        sizeof(g_riverPsDxbc),
        nullptr,
        newPs.GetAddressOf()
    );
    if (FAILED(hr)) {
        LogError("D3DRenderer", "CreatePixelShader(embedded DXBC) failed: " + Logger::FormatHResult(hr));
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(shaderMutex_);
        vertexShader_ = std::move(newVs);
        pixelShader_ = std::move(newPs);
        lastValidShaderSource_.clear();
        lastValidShaderName_ = "embedded-dxbc";
        flushDebugAfterDraw_ = true;
    }

    const double elapsedMs = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - startTime
    ).count();
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(2)
        << "Loaded embedded precompiled river shaders (DXBC vs=" << sizeof(g_riverVsDxbc)
        << "B, ps=" << sizeof(g_riverPsDxbc) << "B) in " << elapsedMs << " ms.";
    LogInfo("D3DRenderer", oss.str());
    return true;
}

bool D3DRenderer::LoadRiverShaderFromFile(const std::filesystem::path& shaderPath) {
    lastShaderPath_ = shaderPath;
    std::string source;
    std::string readErr;
    if (!FileWatcher::ReadFileWithRetry(shaderPath, source, readErr)) {
        LogError(
            "D3DRenderer",
            "Failed to read river shader '" + Logger::WideToUtf8(shaderPath.wstring()) + "': " + readErr
        );
        return false;
    }
    return ReloadRiverShaderFromSource(source, Logger::WideToUtf8(shaderPath.wstring()));
}

bool D3DRenderer::ReloadRiverShaderFromSource(std::string_view hlslSource, std::string_view sourceName) {
    if (!device_) {
        LogError("D3DRenderer", "ReloadRiverShaderFromSource called before D3D11 device initialization.");
        return false;
    }
    if (hlslSource.empty()) {
        LogError("D3DRenderer", "Refusing to compile empty HLSL source (" + std::string(sourceName) + "); keeping previous shader.");
        return false;
    }

    const auto compileStart = std::chrono::steady_clock::now();

    UINT compileFlags = D3DCOMPILE_ENABLE_STRICTNESS;
#ifdef _DEBUG
    compileFlags |= D3DCOMPILE_DEBUG | D3DCOMPILE_SKIP_OPTIMIZATION;
#else
    compileFlags |= D3DCOMPILE_OPTIMIZATION_LEVEL3;
#endif

    const std::string nameStr(sourceName.empty() ? "river.hlsl" : sourceName);

    Microsoft::WRL::ComPtr<ID3DBlob> vsBlob;
    Microsoft::WRL::ComPtr<ID3DBlob> errBlob;
    HRESULT hr = ::D3DCompile(
        hlslSource.data(),
        hlslSource.size(),
        nameStr.c_str(),
        nullptr,
        D3D_COMPILE_STANDARD_FILE_INCLUDE,
        "VSMain",
        "vs_5_0",
        compileFlags,
        0,
        vsBlob.GetAddressOf(),
        errBlob.GetAddressOf()
    );
    const std::string vsDiag = ExtractBlobString(errBlob.Get());
    if (FAILED(hr)) {
        LogError(
            "D3DRenderer",
            "River VSMain compile failed (" + nameStr + "): " + Logger::FormatHResult(hr) +
                (vsDiag.empty() ? "" : "\n" + vsDiag)
        );
        return false;
    }
    if (!vsDiag.empty()) {
        LogWarn("D3DRenderer", "River VSMain warnings (" + nameStr + "):\n" + vsDiag);
    }

    Microsoft::WRL::ComPtr<ID3D11VertexShader> newVs;
    hr = device_->CreateVertexShader(
        vsBlob->GetBufferPointer(),
        vsBlob->GetBufferSize(),
        nullptr,
        newVs.GetAddressOf()
    );
    if (FAILED(hr)) {
        LogError("D3DRenderer", "CreateVertexShader failed: " + Logger::FormatHResult(hr));
        return false;
    }

    Microsoft::WRL::ComPtr<ID3DBlob> psBlob;
    errBlob.Reset();
    hr = ::D3DCompile(
        hlslSource.data(),
        hlslSource.size(),
        nameStr.c_str(),
        nullptr,
        D3D_COMPILE_STANDARD_FILE_INCLUDE,
        "PSMain",
        "ps_5_0",
        compileFlags,
        0,
        psBlob.GetAddressOf(),
        errBlob.GetAddressOf()
    );
    const std::string psDiag = ExtractBlobString(errBlob.Get());
    if (FAILED(hr)) {
        LogError(
            "D3DRenderer",
            "River PSMain compile failed (" + nameStr + "): " + Logger::FormatHResult(hr) +
                (psDiag.empty() ? "" : "\n" + psDiag)
        );
        return false;
    }
    if (!psDiag.empty()) {
        LogWarn("D3DRenderer", "River PSMain warnings (" + nameStr + "):\n" + psDiag);
    }

    Microsoft::WRL::ComPtr<ID3D11PixelShader> newPs;
    hr = device_->CreatePixelShader(
        psBlob->GetBufferPointer(),
        psBlob->GetBufferSize(),
        nullptr,
        newPs.GetAddressOf()
    );
    if (FAILED(hr)) {
        LogError("D3DRenderer", "CreatePixelShader failed: " + Logger::FormatHResult(hr));
        return false;
    }

    bool wasReload = false;
    {
        std::lock_guard<std::mutex> lock(shaderMutex_);
        wasReload = (vertexShader_ != nullptr && pixelShader_ != nullptr);
        vertexShader_ = std::move(newVs);
        pixelShader_ = std::move(newPs);
        lastValidShaderSource_.assign(hlslSource.data(), hlslSource.size());
        lastValidShaderName_ = nameStr;
        flushDebugAfterDraw_ = true;
    }

    const double elapsedMs = std::chrono::duration<double, std::milli>(
        std::chrono::steady_clock::now() - compileStart
    ).count();
    std::ostringstream oss;
    oss << std::fixed << std::setprecision(1)
        << (wasReload ? "Hot-reloaded" : "Compiled")
        << " river shaders (" << nameStr << ") in " << elapsedMs << " ms.";
    LogInfo("D3DRenderer", oss.str());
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

bool D3DRenderer::RecreateSurface(
    std::uint32_t widthPx,
    std::uint32_t heightPx,
    float logicalWidth,
    float logicalHeight
) {
    logicalWidth_ = std::max(1.0f, logicalWidth);
    logicalHeight_ = std::max(1.0f, logicalHeight);
    LogInfo(
        "D3DRenderer",
        "Recreating cross-process surface (" + std::to_string(widthPx) + "x" + std::to_string(heightPx) + " px)."
    );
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

void D3DRenderer::NoteDeviceError(const char* stage, HRESULT hr) {
    if (!IsDeviceLostHResult(hr)) {
        return;
    }
    deviceLost_ = true;
    std::string reasonStr = "N/A";
    if (device_) {
        reasonStr = Logger::FormatHResult(device_->GetDeviceRemovedReason());
    }
    LogError(
        "D3DRenderer",
        std::string(stage) + " detected GPU device loss (" + Logger::FormatHResult(hr) +
            ", GetDeviceRemovedReason=" + reasonStr + "); scheduling full device recovery."
    );
}

void D3DRenderer::ReleaseAllDeviceResources() noexcept {
    if (context_) {
        context_->OMSetRenderTargets(0, nullptr, nullptr);
        context_->ClearState();
        context_->Flush();
    }
    {
        std::lock_guard<std::mutex> lock(shaderMutex_);
        vertexShader_.Reset();
        pixelShader_.Reset();
    }
    rtv_.Reset();
    swapChain_.Reset();
    surfaceHandle_.Reset();
    blendState_.Reset();
    rasterizerState_.Reset();
    linearClampSampler_.Reset();
    tideSrv_.Reset();
    tideTexture_.Reset();
    riverConstantBuffer_.Reset();
    infoQueue_.Reset();
    factoryMedia_.Reset();
    context_.Reset();
    device_.Reset();
}

bool D3DRenderer::RecoverDevice(
    std::uint32_t widthPx,
    std::uint32_t heightPx,
    float logicalWidth,
    float logicalHeight
) {
    logicalWidth_ = std::max(1.0f, logicalWidth);
    logicalHeight_ = std::max(1.0f, logicalHeight);

    LogWarn(
        "D3DRenderer",
        "RecoverDevice: tearing down and recreating D3D11 device, shaders, and shared surface (" +
            std::to_string(widthPx) + "x" + std::to_string(heightPx) + " px, " +
            std::to_string(static_cast<int>(logicalWidth_)) + "x" +
            std::to_string(static_cast<int>(logicalHeight_)) + " logical)."
    );

    ReleaseAllDeviceResources();
    deviceLost_ = false;

    if (!CreateDeviceAndFactory()) {
        deviceLost_ = true;
        return false;
    }
    if (!CreatePipelineResources()) {
        deviceLost_ = true;
        return false;
    }

    std::string cachedSource;
    std::string cachedName;
    {
        std::lock_guard<std::mutex> lock(shaderMutex_);
        cachedSource = lastValidShaderSource_;
        cachedName = lastValidShaderName_;
    }

    bool shaderOk = false;
    if (!cachedSource.empty()) {
        shaderOk = ReloadRiverShaderFromSource(cachedSource, cachedName);
        if (!shaderOk) {
            LogWarn("D3DRenderer", "RecoverDevice: cached external shader recompile failed; falling back to embedded DXBC.");
        }
    }
    if (!shaderOk) {
        shaderOk = LoadEmbeddedRiverShaders();
    }
    if (!shaderOk) {
        LogError("D3DRenderer", "RecoverDevice: failed to rebuild river shaders.");
        deviceLost_ = true;
        return false;
    }

    if (!CreateSurfaceAndSwapChain(widthPx, heightPx)) {
        deviceLost_ = true;
        return false;
    }

    FlushDebugMessages();
    LogInfo("D3DRenderer", "RecoverDevice SUCCEEDED; new cross-process surface ready for re-mount.");
    return true;
}

bool D3DRenderer::Resize(
    std::uint32_t widthPx,
    std::uint32_t heightPx,
    float logicalWidth,
    float logicalHeight
) {
    const float nextLogicalW = std::max(1.0f, logicalWidth);
    const float nextLogicalH = std::max(1.0f, logicalHeight);
    const bool logicalChanged =
        std::fabs(logicalWidth_ - nextLogicalW) > 0.25f ||
        std::fabs(logicalHeight_ - nextLogicalH) > 0.25f;
    logicalWidth_ = nextLogicalW;
    logicalHeight_ = nextLogicalH;

    const std::uint32_t targetW = std::max<std::uint32_t>(1u, widthPx);
    const std::uint32_t targetH = std::max<std::uint32_t>(1u, heightPx);
    if (targetW == widthPx_ && targetH == heightPx_) {
        if (logicalChanged) {
            std::ostringstream oss;
            oss << std::fixed << std::setprecision(1)
                << "Updated logical taskbar dimensions without backbuffer resize: "
                << logicalWidth_ << "x" << logicalHeight_ << " DIP (" << widthPx_ << "x" << heightPx_ << " px).";
            LogInfo("D3DRenderer", oss.str());
        }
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
        NoteDeviceError("ResizeBuffers", hr);
        return false;
    }

    widthPx_ = targetW;
    heightPx_ = targetH;
    if (!CreateRenderTargetView()) {
        return false;
    }

    std::ostringstream oss;
    oss << std::fixed << std::setprecision(1)
        << "SwapChain resized to " << widthPx_ << "x" << heightPx_
        << " px (" << logicalWidth_ << "x" << logicalHeight_ << " logical).";
    LogInfo("D3DRenderer", oss.str());
    return true;
}

bool D3DRenderer::RenderClearTransparent() {
    if (deviceLost_ || !device_ || !context_ || !swapChain_ || !rtv_) {
        return false;
    }
    const float clearColor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    ID3D11RenderTargetView* rtvRaw = rtv_.Get();
    context_->OMSetRenderTargets(1, &rtvRaw, nullptr);
    context_->ClearRenderTargetView(rtvRaw, clearColor);

    const HRESULT hr = swapChain_->Present(0, 0);
    if (FAILED(hr)) {
        LogError("D3DRenderer", "RenderClearTransparent Present failed: " + Logger::FormatHResult(hr));
        NoteDeviceError("RenderClearTransparent::Present", hr);
        return false;
    }
    return true;
}

bool D3DRenderer::RenderRiver(const RenderFrame& frame, const AppConfig& config) {
    Microsoft::WRL::ComPtr<ID3D11VertexShader> activeVs;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> activePs;
    bool shouldFlushDebug = false;
    {
        std::lock_guard<std::mutex> lock(shaderMutex_);
        activeVs = vertexShader_;
        activePs = pixelShader_;
        shouldFlushDebug = flushDebugAfterDraw_;
        flushDebugAfterDraw_ = false;
    }

    if (deviceLost_ || !device_ || !context_ || !swapChain_ || !rtv_ || !activeVs || !activePs) {
        return false;
    }

    // 1. Upload 64x1 1D tide heightfield texture
    D3D11_MAPPED_SUBRESOURCE mappedTex{};
    const HRESULT hrTex = context_->Map(tideTexture_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mappedTex);
    if (FAILED(hrTex)) {
        LogError("D3DRenderer", "Map(tideTexture) failed: " + Logger::FormatHResult(hrTex));
        NoteDeviceError("Map(tideTexture)", hrTex);
        return false;
    }
    if (mappedTex.RowPitch >= frame.tideTexBytes.size()) {
        std::memcpy(mappedTex.pData, frame.tideTexBytes.data(), frame.tideTexBytes.size());
    } else {
        LogError(
            "D3DRenderer",
            "Unexpected tideTexture RowPitch=" + std::to_string(mappedTex.RowPitch) +
                " < expected " + std::to_string(frame.tideTexBytes.size())
        );
        context_->Unmap(tideTexture_.Get(), 0);
        return false;
    }
    context_->Unmap(tideTexture_.Get(), 0);

    // 2. Upload 896B RiverConstants cbuffer (8 concurrent pigment layers per slot)
    D3D11_MAPPED_SUBRESOURCE mappedCb{};
    const HRESULT hrCb = context_->Map(riverConstantBuffer_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mappedCb);
    if (FAILED(hrCb)) {
        LogError("D3DRenderer", "Map(riverConstantBuffer) failed: " + Logger::FormatHResult(hrCb));
        NoteDeviceError("Map(riverConstantBuffer)", hrCb);
        return false;
    }

    RiverConstants cb{};
    cb.maxTide = frame.maxTide;
    cb.time = frame.simTime;
    cb.attached = frame.attached;
    cb.shoreline = frame.shorelineSmooth;

    cb.mouseX = frame.mouseX;
    cb.mouseE = frame.mouseEnergy;
    cb.lightTheme = frame.systemUsesLightTheme ? 1.0f : 0.0f;
    cb.enableTrayClamp = (config.trayReadabilityMode == "fluid") ? 1.0f : 0.0f;

    cb.taskbarWidthLogical = logicalWidth_;
    cb.taskbarHeightLogical = logicalHeight_;
    cb.dualSplitWeight = frame.dualSplitWeight;
    cb.splitBoundaryX = frame.splitBoundaryX;
    cb.dualSplitDive = frame.dualSplitDive;

    CopyRgb(cb.wpDeep, frame.wallpaper.deep);
    cb.windowColorScale = std::clamp(static_cast<float>(config.windowColorPercent) / 40.0f, 0.25f, 1.875f);

    CopyRgb(cb.wpBlue, frame.wallpaper.blue);
    cb.streamSharpness = std::clamp(config.streamSharpness, 0.0f, 1.0f);

    CopyRgb(cb.wpSkyMist, frame.wallpaper.skyMist);
    cb.slopeFlowFollow = std::clamp(config.slopeFlowFollow, 0.20f, 1.0f);

    const int clampedShoreMin = std::clamp(config.shorelineMinPx, 0, 20);
    const int clampedShoreMax = std::clamp(std::max(clampedShoreMin, config.shorelineMaxPx), 0, 20);

    CopyRgb(cb.wpLavender, frame.wallpaper.lavender);
    cb.shorelineMinPx = static_cast<float>(clampedShoreMin);

    CopyRgb(cb.wpPeach, frame.wallpaper.peach);
    cb.shorelineMaxPx = static_cast<float>(clampedShoreMax);

    for (std::size_t i = 0; i < kMaxPigmentLayers; ++i) {
        CopyPigmentLayer(cb.primaryLayers[i], frame.primaryLayers[i]);
        CopyPigmentLayer(cb.secondaryLayers[i], frame.secondaryLayers[i]);
    }

    std::memcpy(mappedCb.pData, &cb, sizeof(cb));
    context_->Unmap(riverConstantBuffer_.Get(), 0);

    // 3. Clear strictly to transparent black (0, 0, 0, 0) for PREMULTIPLIED composition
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
    context_->VSSetShader(activeVs.Get(), nullptr, 0);
    context_->PSSetShader(activePs.Get(), nullptr, 0);

    ID3D11Buffer* cbRaw = riverConstantBuffer_.Get();
    context_->PSSetConstantBuffers(0, 1, &cbRaw);

    ID3D11ShaderResourceView* srvRaw = tideSrv_.Get();
    context_->PSSetShaderResources(0, 1, &srvRaw);

    ID3D11SamplerState* sampRaw = linearClampSampler_.Get();
    context_->PSSetSamplers(0, 1, &sampRaw);

    context_->Draw(3, 0);

    // Unbind SRV cleanly to avoid any Debug Layer hazard warnings on next frame's discard map
    ID3D11ShaderResourceView* nullSrv = nullptr;
    context_->PSSetShaderResources(0, 1, &nullSrv);

    const HRESULT hrPresent = swapChain_->Present(0, 0);
    if (FAILED(hrPresent)) {
        LogError("D3DRenderer", "SwapChain::Present failed: " + Logger::FormatHResult(hrPresent));
        NoteDeviceError("RenderRiver::Present", hrPresent);
        FlushDebugMessages();
        return false;
    }

    if (shouldFlushDebug) {
        FlushDebugMessages();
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
