#pragma once

#include "core/raii.hpp"

#include <d3d11.h>
#include <dxgi1_3.h>
#include <wrl/client.h>

#include <cstdint>

namespace tintide::render {

class D3DRenderer {
public:
    D3DRenderer() = default;
    ~D3DRenderer() = default;

    D3DRenderer(const D3DRenderer&) = delete;
    D3DRenderer& operator=(const D3DRenderer&) = delete;

    bool Initialize(std::uint32_t widthPx, std::uint32_t heightPx);
    bool RecreateSurface(std::uint32_t widthPx, std::uint32_t heightPx);
    bool Resize(std::uint32_t widthPx, std::uint32_t heightPx);

    bool RenderTestGradient(float timeSeconds);
    bool RenderClearTransparent();

    void FlushDebugMessages();

    [[nodiscard]] HANDLE SharedSurfaceHandle() const noexcept { return surfaceHandle_.Get(); }
    [[nodiscard]] std::uint32_t Width() const noexcept { return widthPx_; }
    [[nodiscard]] std::uint32_t Height() const noexcept { return heightPx_; }
    [[nodiscard]] bool IsReady() const noexcept {
        return device_ && context_ && swapChain_ && rtv_ && surfaceHandle_;
    }

private:
    bool CreateDeviceAndFactory();
    bool CreateSurfaceAndSwapChain(std::uint32_t widthPx, std::uint32_t heightPx);
    bool CreateRenderTargetView();
    bool CompileTestShaders();

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<ID3D11InfoQueue> infoQueue_;
    Microsoft::WRL::ComPtr<IDXGIFactoryMedia> factoryMedia_;
    Microsoft::WRL::ComPtr<IDXGISwapChain1> swapChain_;
    Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv_;

    Microsoft::WRL::ComPtr<ID3D11VertexShader> vertexShader_;
    Microsoft::WRL::ComPtr<ID3D11PixelShader> testPixelShader_;
    Microsoft::WRL::ComPtr<ID3D11Buffer> testConstantBuffer_;
    Microsoft::WRL::ComPtr<ID3D11RasterizerState> rasterizerState_;
    Microsoft::WRL::ComPtr<ID3D11BlendState> blendState_;

    UniqueHandle surfaceHandle_;
    std::uint32_t widthPx_ = 0;
    std::uint32_t heightPx_ = 0;
};

} // namespace tintide::render
