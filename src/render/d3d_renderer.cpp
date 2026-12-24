#include "render/d3d_renderer.hpp"

#include "core/display_recovery.hpp"
#include "core/file_watcher.hpp"
#include "core/logger.hpp"
#include "render/river_constants.hpp"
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
    const std::vector<TaskbarSurfaceSpec>& specs,
    const std::filesystem::path& shaderPath
) {
    if (specs.empty()) {
        LogError("D3DRenderer", "Initialize called with empty TaskbarSurfaceSpec list.");
        return false;
    }

    LogInfo(
        "D3DRenderer",
        "Initializing shared D3D11 renderer for " + std::to_string(specs.size()) + " taskbar surface(s)."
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

    if (!RecreateAllSurfaces(specs)) {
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

    LogInfo(
        "D3DRenderer",
        "River pipeline resources ready (" + std::to_string(sizeof(RiverConstants)) +
            "B cbuffer + 64x1 RGBA8 tide texture + linear clamp sampler)."
    );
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

D3DRenderer::SurfaceTarget* D3DRenderer::FindTarget(std::uint64_t taskbarKey) noexcept {
    for (auto& target : targets_) {
        if (target.taskbarKey == taskbarKey) {
            return &target;
        }
    }
    return nullptr;
}

const D3DRenderer::SurfaceTarget* D3DRenderer::FindTarget(std::uint64_t taskbarKey) const noexcept {
    for (const auto& target : targets_) {
        if (target.taskbarKey == taskbarKey) {
            return &target;
        }
    }
    return nullptr;
}

HANDLE D3DRenderer::SharedSurfaceHandle(std::uint64_t taskbarKey) const noexcept {
    const SurfaceTarget* target = FindTarget(taskbarKey);
    return (target != nullptr) ? target->surfaceHandle.Get() : nullptr;
}

std::vector<TaskbarSurfaceSpec> D3DRenderer::CurrentSurfaceSpecs() const {
    std::vector<TaskbarSurfaceSpec> specs;
    specs.reserve(targets_.size());
    for (const auto& t : targets_) {
        specs.push_back(TaskbarSurfaceSpec{
            t.taskbarKey,
            t.isPrimary,
            SurfaceSpec{t.widthPx, t.heightPx, t.logicalWidth, t.logicalHeight}
        });
    }
    return specs;
}

bool D3DRenderer::CreateRenderTargetView(
    IDXGISwapChain1* swapChain,
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView>& outRtv
) {
    if (swapChain == nullptr || !device_) {
        return false;
    }
    Microsoft::WRL::ComPtr<ID3D11Texture2D> backBuffer;
    HRESULT hr = swapChain->GetBuffer(0, IID_PPV_ARGS(backBuffer.GetAddressOf()));
    if (FAILED(hr)) {
        LogError("D3DRenderer", "IDXGISwapChain1::GetBuffer(0) failed: " + Logger::FormatHResult(hr));
        return false;
    }

    hr = device_->CreateRenderTargetView(backBuffer.Get(), nullptr, outRtv.ReleaseAndGetAddressOf());
    if (FAILED(hr)) {
        LogError("D3DRenderer", "CreateRenderTargetView failed: " + Logger::FormatHResult(hr));
        return false;
    }
    return true;
}

bool D3DRenderer::CreateSurfaceTarget(const TaskbarSurfaceSpec& spec, SurfaceTarget& outTarget) {
    if (!device_ || !factoryMedia_) {
        return false;
    }

    outTarget = SurfaceTarget{};
    outTarget.taskbarKey = spec.taskbarKey;
    outTarget.isPrimary = spec.isPrimary;
    outTarget.widthPx = std::max<std::uint32_t>(1u, spec.spec.widthPx);
    outTarget.heightPx = std::max<std::uint32_t>(1u, spec.spec.heightPx);
    outTarget.logicalWidth = std::max(1.0f, spec.spec.logicalWidth);
    outTarget.logicalHeight = std::max(1.0f, spec.spec.logicalHeight);

    const HRESULT hrHandle = ::DCompositionCreateSurfaceHandle(
        COMPOSITIONOBJECT_ALL_ACCESS,
        nullptr,
        outTarget.surfaceHandle.Put()
    );
    if (FAILED(hrHandle) || !outTarget.surfaceHandle) {
        LogError("D3DRenderer", "DCompositionCreateSurfaceHandle failed: " + Logger::FormatHResult(hrHandle));
        return false;
    }

    DXGI_SWAP_CHAIN_DESC1 desc{};
    desc.Width = outTarget.widthPx;
    desc.Height = outTarget.heightPx;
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
        outTarget.surfaceHandle.Get(),
        &desc,
        nullptr,
        outTarget.swapChain.ReleaseAndGetAddressOf()
    );
    if (FAILED(hrSc)) {
        LogError(
            "D3DRenderer",
            "CreateSwapChainForCompositionSurfaceHandle failed: " + Logger::FormatHResult(hrSc)
        );
        NoteDeviceError("CreateSwapChainForCompositionSurfaceHandle", hrSc);
        return false;
    }

    if (!CreateRenderTargetView(outTarget.swapChain.Get(), outTarget.rtv)) {
        return false;
    }

    std::ostringstream oss;
    oss << "Created PREMULTIPLIED SwapChain for taskbar=0x" << std::hex << outTarget.taskbarKey
        << std::dec << (outTarget.isPrimary ? " [Primary] " : " [Secondary] ")
        << outTarget.widthPx << "x" << outTarget.heightPx
        << " px (" << std::fixed << std::setprecision(1) << outTarget.logicalWidth << "x" << outTarget.logicalHeight
        << " DIP) surfaceHandle=0x" << std::hex << reinterpret_cast<std::uintptr_t>(outTarget.surfaceHandle.Get());
    LogInfo("D3DRenderer", oss.str());
    return true;
}

bool D3DRenderer::ResizeSurfaceTarget(SurfaceTarget& target, const TaskbarSurfaceSpec& spec) {
    target.isPrimary = spec.isPrimary;
    const float nextLogicalW = std::max(1.0f, spec.spec.logicalWidth);
    const float nextLogicalH = std::max(1.0f, spec.spec.logicalHeight);
    const bool logicalChanged =
        std::fabs(target.logicalWidth - nextLogicalW) > 0.25f ||
        std::fabs(target.logicalHeight - nextLogicalH) > 0.25f;
    target.logicalWidth = nextLogicalW;
    target.logicalHeight = nextLogicalH;

    const std::uint32_t targetW = std::max<std::uint32_t>(1u, spec.spec.widthPx);
    const std::uint32_t targetH = std::max<std::uint32_t>(1u, spec.spec.heightPx);
    if (targetW == target.widthPx && targetH == target.heightPx) {
        if (logicalChanged) {
            std::ostringstream oss;
            oss << "Updated logical taskbar dimensions for 0x" << std::hex << target.taskbarKey
                << std::dec << ": " << std::fixed << std::setprecision(1)
                << target.logicalWidth << "x" << target.logicalHeight << " DIP ("
                << target.widthPx << "x" << target.heightPx << " px).";
            LogInfo("D3DRenderer", oss.str());
        }
        return true;
    }
    if (!target.swapChain || !context_) {
        return false;
    }

    context_->OMSetRenderTargets(0, nullptr, nullptr);
    target.rtv.Reset();

    const HRESULT hr = target.swapChain->ResizeBuffers(0, targetW, targetH, DXGI_FORMAT_UNKNOWN, 0);
    if (FAILED(hr)) {
        LogError("D3DRenderer", "IDXGISwapChain1::ResizeBuffers failed: " + Logger::FormatHResult(hr));
        NoteDeviceError("ResizeBuffers", hr);
        return false;
    }

    target.widthPx = targetW;
    target.heightPx = targetH;
    if (!CreateRenderTargetView(target.swapChain.Get(), target.rtv)) {
        return false;
    }

    std::ostringstream oss;
    oss << "Resized SwapChain for taskbar=0x" << std::hex << target.taskbarKey
        << std::dec << " to " << target.widthPx << "x" << target.heightPx
        << " px (" << std::fixed << std::setprecision(1) << target.logicalWidth << "x" << target.logicalHeight
        << " DIP).";
    LogInfo("D3DRenderer", oss.str());
    return true;
}

bool D3DRenderer::RecreateAllSurfaces(const std::vector<TaskbarSurfaceSpec>& specs) {
    if (specs.empty() || !device_ || !factoryMedia_) {
        return false;
    }
    if (context_) {
        context_->OMSetRenderTargets(0, nullptr, nullptr);
    }
    targets_.clear();
    targets_.reserve(specs.size());

    bool primaryOk = false;
    for (const auto& spec : specs) {
        SurfaceTarget created{};
        if (CreateSurfaceTarget(spec, created)) {
            if (created.isPrimary) {
                primaryOk = true;
            }
            targets_.push_back(std::move(created));
        } else if (spec.isPrimary) {
            LogError("D3DRenderer", "Failed to create primary taskbar SwapChain.");
            return false;
        } else {
            std::ostringstream oss;
            oss << "Skipping secondary taskbar 0x" << std::hex << spec.taskbarKey
                << " after SwapChain creation failure.";
            LogWarn("D3DRenderer", oss.str());
        }
    }
    return primaryOk || !targets_.empty();
}

bool D3DRenderer::SyncSurfaces(
    const std::vector<TaskbarSurfaceSpec>& specs,
    std::vector<std::uint64_t>& outCreatedKeys
) {
    outCreatedKeys.clear();
    if (deviceLost_ || !device_ || !factoryMedia_ || specs.empty()) {
        return false;
    }

    // Remove targets no longer present in specs
    auto it = targets_.begin();
    while (it != targets_.end()) {
        const bool stillPresent = std::any_of(
            specs.begin(),
            specs.end(),
            [&](const TaskbarSurfaceSpec& s) { return s.taskbarKey == it->taskbarKey; }
        );
        if (!stillPresent) {
            std::ostringstream oss;
            oss << "Releasing removed taskbar SwapChain 0x" << std::hex << it->taskbarKey;
            LogInfo("D3DRenderer", oss.str());
            if (context_) {
                context_->OMSetRenderTargets(0, nullptr, nullptr);
            }
            it = targets_.erase(it);
        } else {
            ++it;
        }
    }

    // Update existing targets or create newly added ones
    for (const auto& spec : specs) {
        SurfaceTarget* existing = FindTarget(spec.taskbarKey);
        if (existing != nullptr) {
            if (!ResizeSurfaceTarget(*existing, spec)) {
                return false;
            }
        } else {
            SurfaceTarget created{};
            if (!CreateSurfaceTarget(spec, created)) {
                if (deviceLost_ || spec.isPrimary) {
                    return false;
                }
                continue;
            }
            outCreatedKeys.push_back(created.taskbarKey);
            targets_.push_back(std::move(created));
        }
    }

    return !targets_.empty();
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
    targets_.clear();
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

bool D3DRenderer::RecoverDevice(const std::vector<TaskbarSurfaceSpec>& specs) {
    if (specs.empty()) {
        return false;
    }

    LogWarn(
        "D3DRenderer",
        "RecoverDevice: tearing down and recreating shared D3D11 device, shaders, and " +
            std::to_string(specs.size()) + " taskbar surface(s)."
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

    if (!RecreateAllSurfaces(specs)) {
        deviceLost_ = true;
        return false;
    }

    FlushDebugMessages();
    LogInfo("D3DRenderer", "RecoverDevice SUCCEEDED; all cross-process surfaces ready for re-mount.");
    return true;
}

bool D3DRenderer::RenderClearTransparentAll() {
    if (deviceLost_ || !device_ || !context_ || targets_.empty()) {
        return false;
    }
    const float clearColor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    bool allOk = true;
    for (auto& target : targets_) {
        if (!target.swapChain || !target.rtv) {
            continue;
        }
        ID3D11RenderTargetView* rtvRaw = target.rtv.Get();
        context_->OMSetRenderTargets(1, &rtvRaw, nullptr);
        context_->ClearRenderTargetView(rtvRaw, clearColor);

        const HRESULT hr = target.swapChain->Present(0, 0);
        if (FAILED(hr)) {
            LogError("D3DRenderer", "RenderClearTransparentAll Present failed: " + Logger::FormatHResult(hr));
            NoteDeviceError("RenderClearTransparentAll::Present", hr);
            allOk = false;
            if (deviceLost_) {
                break;
            }
        }
    }
    context_->OMSetRenderTargets(0, nullptr, nullptr);
    return allOk;
}

bool D3DRenderer::RenderRiverAll(const RenderFrame& frame, const AppConfig& config) {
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

    if (deviceLost_ || !device_ || !context_ || targets_.empty() || !activeVs || !activePs) {
        return false;
    }

    // 1. Upload 64x1 1D tide heightfield texture ONCE per frame (shared across all monitor SwapChains)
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

    // 2. Bind shared pipeline states once
    context_->RSSetState(rasterizerState_.Get());
    context_->OMSetBlendState(blendState_.Get(), nullptr, 0xFFFFFFFFu);
    context_->IASetInputLayout(nullptr);
    context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    context_->VSSetShader(activeVs.Get(), nullptr, 0);
    context_->PSSetShader(activePs.Get(), nullptr, 0);

    ID3D11ShaderResourceView* srvRaw = tideSrv_.Get();
    context_->PSSetShaderResources(0, 1, &srvRaw);
    ID3D11SamplerState* sampRaw = linearClampSampler_.Get();
    context_->PSSetSamplers(0, 1, &sampRaw);

    const float clearColor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    bool allOk = true;

    // 3. Render each taskbar SwapChain with its own logical dimensions (accurate DPI / aspect ratio)
    for (auto& target : targets_) {
        if (!target.swapChain || !target.rtv) {
            continue;
        }

        D3D11_MAPPED_SUBRESOURCE mappedCb{};
        const HRESULT hrCb = context_->Map(riverConstantBuffer_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mappedCb);
        if (FAILED(hrCb)) {
            LogError("D3DRenderer", "Map(riverConstantBuffer) failed: " + Logger::FormatHResult(hrCb));
            NoteDeviceError("Map(riverConstantBuffer)", hrCb);
            allOk = false;
            break;
        }
        const RiverConstants cb = BuildRiverConstants(frame, config, target.logicalWidth, target.logicalHeight);
        std::memcpy(mappedCb.pData, &cb, sizeof(cb));
        context_->Unmap(riverConstantBuffer_.Get(), 0);

        ID3D11Buffer* cbRaw = riverConstantBuffer_.Get();
        context_->PSSetConstantBuffers(0, 1, &cbRaw);

        ID3D11RenderTargetView* rtvRaw = target.rtv.Get();
        context_->OMSetRenderTargets(1, &rtvRaw, nullptr);
        context_->ClearRenderTargetView(rtvRaw, clearColor);

        D3D11_VIEWPORT vp{};
        vp.TopLeftX = 0.0f;
        vp.TopLeftY = 0.0f;
        vp.Width = static_cast<float>(target.widthPx);
        vp.Height = static_cast<float>(target.heightPx);
        vp.MinDepth = 0.0f;
        vp.MaxDepth = 1.0f;
        context_->RSSetViewports(1, &vp);

        context_->Draw(3, 0);

        const HRESULT hrPresent = target.swapChain->Present(0, 0);
        if (FAILED(hrPresent)) {
            LogError("D3DRenderer", "SwapChain::Present failed: " + Logger::FormatHResult(hrPresent));
            NoteDeviceError("RenderRiverAll::Present", hrPresent);
            allOk = false;
            if (deviceLost_) {
                break;
            }
        }
    }

    // Unbind RTV & SRV cleanly to avoid Debug Layer hazard warnings
    context_->OMSetRenderTargets(0, nullptr, nullptr);
    ID3D11ShaderResourceView* nullSrv = nullptr;
    context_->PSSetShaderResources(0, 1, &nullSrv);

    if (shouldFlushDebug || !allOk) {
        FlushDebugMessages();
    }
    return allOk;
}

bool D3DRenderer::RenderFrameBatch(
    const std::vector<SurfaceDrawCommand>& commands,
    const AppConfig& config
) {
    if (deviceLost_ || !device_ || !context_ || targets_.empty()) {
        return false;
    }

    bool anyRiverDraw = false;
    bool anyAction = false;
    for (const auto& cmd : commands) {
        if (cmd.action == SurfaceDrawAction::RenderRiver && cmd.frame != nullptr) {
            anyRiverDraw = true;
            anyAction = true;
        } else if (cmd.action == SurfaceDrawAction::ClearTransparent) {
            anyAction = true;
        }
    }
    if (!anyAction) {
        return true;
    }

    Microsoft::WRL::ComPtr<ID3D11VertexShader> activeVs;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> activePs;
    bool shouldFlushDebug = false;
    if (anyRiverDraw) {
        {
            std::lock_guard<std::mutex> lock(shaderMutex_);
            activeVs = vertexShader_;
            activePs = pixelShader_;
            shouldFlushDebug = flushDebugAfterDraw_;
            flushDebugAfterDraw_ = false;
        }
        if (!activeVs || !activePs) {
            return false;
        }

        context_->RSSetState(rasterizerState_.Get());
        context_->OMSetBlendState(blendState_.Get(), nullptr, 0xFFFFFFFFu);
        context_->IASetInputLayout(nullptr);
        context_->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        context_->VSSetShader(activeVs.Get(), nullptr, 0);
        context_->PSSetShader(activePs.Get(), nullptr, 0);

        ID3D11ShaderResourceView* srvRaw = tideSrv_.Get();
        context_->PSSetShaderResources(0, 1, &srvRaw);
        ID3D11SamplerState* sampRaw = linearClampSampler_.Get();
        context_->PSSetSamplers(0, 1, &sampRaw);
    }

    const float clearColor[4] = {0.0f, 0.0f, 0.0f, 0.0f};
    bool allOk = true;

    for (const auto& cmd : commands) {
        if (cmd.action == SurfaceDrawAction::Skip) {
            continue;
        }
        SurfaceTarget* target = FindTarget(cmd.taskbarKey);
        if (target == nullptr || !target->swapChain || !target->rtv) {
            continue;
        }

        if (cmd.action == SurfaceDrawAction::ClearTransparent) {
            ID3D11RenderTargetView* rtvRaw = target->rtv.Get();
            context_->OMSetRenderTargets(1, &rtvRaw, nullptr);
            context_->ClearRenderTargetView(rtvRaw, clearColor);

            const HRESULT hrPresent = target->swapChain->Present(0, 0);
            if (FAILED(hrPresent)) {
                LogError("D3DRenderer", "RenderFrameBatch(Clear) Present failed: " + Logger::FormatHResult(hrPresent));
                NoteDeviceError("RenderFrameBatch(Clear)::Present", hrPresent);
                allOk = false;
                if (deviceLost_) {
                    break;
                }
            }
            continue;
        }

        if (cmd.action == SurfaceDrawAction::RenderRiver && cmd.frame != nullptr) {
            D3D11_MAPPED_SUBRESOURCE mappedTex{};
            const HRESULT hrTex = context_->Map(tideTexture_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mappedTex);
            if (FAILED(hrTex)) {
                LogError("D3DRenderer", "RenderFrameBatch Map(tideTexture) failed: " + Logger::FormatHResult(hrTex));
                NoteDeviceError("RenderFrameBatch::Map(tideTexture)", hrTex);
                allOk = false;
                break;
            }
            if (mappedTex.RowPitch >= cmd.frame->tideTexBytes.size()) {
                std::memcpy(mappedTex.pData, cmd.frame->tideTexBytes.data(), cmd.frame->tideTexBytes.size());
            } else {
                LogError(
                    "D3DRenderer",
                    "Unexpected tideTexture RowPitch=" + std::to_string(mappedTex.RowPitch) +
                        " < expected " + std::to_string(cmd.frame->tideTexBytes.size())
                );
                context_->Unmap(tideTexture_.Get(), 0);
                allOk = false;
                break;
            }
            context_->Unmap(tideTexture_.Get(), 0);

            D3D11_MAPPED_SUBRESOURCE mappedCb{};
            const HRESULT hrCb = context_->Map(riverConstantBuffer_.Get(), 0, D3D11_MAP_WRITE_DISCARD, 0, &mappedCb);
            if (FAILED(hrCb)) {
                LogError("D3DRenderer", "RenderFrameBatch Map(riverConstantBuffer) failed: " + Logger::FormatHResult(hrCb));
                NoteDeviceError("RenderFrameBatch::Map(riverConstantBuffer)", hrCb);
                allOk = false;
                break;
            }
            const RiverConstants cb = BuildRiverConstants(*cmd.frame, config, target->logicalWidth, target->logicalHeight);
            std::memcpy(mappedCb.pData, &cb, sizeof(cb));
            context_->Unmap(riverConstantBuffer_.Get(), 0);

            ID3D11Buffer* cbRaw = riverConstantBuffer_.Get();
            context_->PSSetConstantBuffers(0, 1, &cbRaw);

            ID3D11RenderTargetView* rtvRaw = target->rtv.Get();
            context_->OMSetRenderTargets(1, &rtvRaw, nullptr);
            context_->ClearRenderTargetView(rtvRaw, clearColor);

            D3D11_VIEWPORT vp{};
            vp.TopLeftX = 0.0f;
            vp.TopLeftY = 0.0f;
            vp.Width = static_cast<float>(target->widthPx);
            vp.Height = static_cast<float>(target->heightPx);
            vp.MinDepth = 0.0f;
            vp.MaxDepth = 1.0f;
            context_->RSSetViewports(1, &vp);

            context_->Draw(3, 0);

            const HRESULT hrPresent = target->swapChain->Present(0, 0);
            if (FAILED(hrPresent)) {
                LogError("D3DRenderer", "RenderFrameBatch(River) Present failed: " + Logger::FormatHResult(hrPresent));
                NoteDeviceError("RenderFrameBatch(River)::Present", hrPresent);
                allOk = false;
                if (deviceLost_) {
                    break;
                }
            }
        }
    }

    context_->OMSetRenderTargets(0, nullptr, nullptr);
    if (anyRiverDraw) {
        ID3D11ShaderResourceView* nullSrv = nullptr;
        context_->PSSetShaderResources(0, 1, &nullSrv);
    }

    if (shouldFlushDebug || !allOk) {
        FlushDebugMessages();
    }
    return allOk;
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
