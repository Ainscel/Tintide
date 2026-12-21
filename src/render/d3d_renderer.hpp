#pragma once

#include "core/config.hpp"
#include "core/raii.hpp"
#include "core/types.hpp"

#include <d3d11.h>
#include <dxgi1_3.h>
#include <wrl/client.h>

#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string_view>

namespace tintide::render {

class D3DRenderer {
public:
    D3DRenderer() = default;
    ~D3DRenderer() = default;

    D3DRenderer(const D3DRenderer&) = delete;
    D3DRenderer& operator=(const D3DRenderer&) = delete;

    bool Initialize(
        std::uint32_t widthPx,
        std::uint32_t heightPx,
        float logicalWidth,
        float logicalHeight,
        const std::filesystem::path& shaderPath
    );
    bool RecreateSurface(
        std::uint32_t widthPx,
        std::uint32_t heightPx,
        float logicalWidth,
        float logicalHeight
    );
    bool Resize(
        std::uint32_t widthPx,
        std::uint32_t heightPx,
        float logicalWidth,
        float logicalHeight
    );
    bool RecoverDevice(
        std::uint32_t widthPx,
        std::uint32_t heightPx,
        float logicalWidth,
        float logicalHeight
    );

    bool LoadEmbeddedRiverShaders();
    bool LoadRiverShaderFromFile(const std::filesystem::path& shaderPath);
    bool ReloadRiverShaderFromSource(std::string_view hlslSource, std::string_view sourceName);

    bool RenderRiver(const RenderFrame& frame, const AppConfig& config);
    bool RenderClearTransparent();

    void FlushDebugMessages();

    [[nodiscard]] HANDLE SharedSurfaceHandle() const noexcept { return surfaceHandle_.Get(); }
    [[nodiscard]] std::uint32_t Width() const noexcept { return widthPx_; }
    [[nodiscard]] std::uint32_t Height() const noexcept { return heightPx_; }
    [[nodiscard]] float LogicalWidth() const noexcept { return logicalWidth_; }
    [[nodiscard]] float LogicalHeight() const noexcept { return logicalHeight_; }
    [[nodiscard]] bool IsDeviceLost() const noexcept { return deviceLost_; }
    [[nodiscard]] bool IsReady() const noexcept {
        return !deviceLost_ && device_ && context_ && swapChain_ && rtv_ && surfaceHandle_ && HasActiveShaders();
    }

private:
    bool CreateDeviceAndFactory();
    bool CreatePipelineResources();
    bool CreateSurfaceAndSwapChain(std::uint32_t widthPx, std::uint32_t heightPx);
    bool CreateRenderTargetView();
    void NoteDeviceError(const char* stage, HRESULT hr);
    void ReleaseAllDeviceResources() noexcept;
    [[nodiscard]] bool HasActiveShaders() const noexcept;

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<ID3D11InfoQueue> infoQueue_;
    Microsoft::WRL::ComPtr<IDXGIFactoryMedia> factoryMedia_;
    Microsoft::WRL::ComPtr<IDXGISwapChain1> swapChain_;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv_;

    mutable std::mutex shaderMutex_;
    Microsoft::WRL::ComPtr<ID3D11VertexShader> vertexShader_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> pixelShader_;
    std::string lastValidShaderSource_;
    std::string lastValidShaderName_;
    std::filesystem::path lastShaderPath_;
    bool flushDebugAfterDraw_ = true;
    bool deviceLost_ = false;

    Microsoft::WRL::ComPtr<ID3D11Buffer> riverConstantBuffer_;
    Microsoft::WRL::ComPtr<ID3D11Texture2D> tideTexture_;
    Microsoft::WRL::ComPtr<ID3D11ShaderResourceView> tideSrv_;
    Microsoft::WRL::ComPtr<ID3D11SamplerState> linearClampSampler_;
    Microsoft::WRL::ComPtr<ID3D11RasterizerState> rasterizerState_;
    Microsoft::WRL::ComPtr<ID3D11BlendState> blendState_;

    UniqueHandle surfaceHandle_;
    std::uint32_t widthPx_ = 0;
    std::uint32_t heightPx_ = 0;
    float logicalWidth_ = 1536.0f;
    float logicalHeight_ = 48.0f;
};

} // namespace tintide::render
