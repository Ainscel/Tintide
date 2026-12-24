#pragma once

#include "core/config.hpp"
#include "core/raii.hpp"
#include "core/snapshot_channel.hpp"
#include "core/types.hpp"

#include <d3d11.h>
#include <dxgi1_3.h>
#include <wrl/client.h>

#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string_view>
#include <vector>

namespace tintide::render {

enum class SurfaceDrawAction : std::uint8_t {
    Skip = 0,
    RenderRiver = 1,
    ClearTransparent = 2
};

struct SurfaceDrawCommand {
    std::uint64_t taskbarKey = 0;
    SurfaceDrawAction action = SurfaceDrawAction::Skip;
    const RenderFrame* frame = nullptr;
};

class D3DRenderer {
public:
    D3DRenderer() = default;
    ~D3DRenderer() = default;

    D3DRenderer(const D3DRenderer&) = delete;
    D3DRenderer& operator=(const D3DRenderer&) = delete;

    bool Initialize(
        const std::vector<TaskbarSurfaceSpec>& specs,
        const std::filesystem::path& shaderPath
    );
    bool RecreateAllSurfaces(const std::vector<TaskbarSurfaceSpec>& specs);
    bool SyncSurfaces(
        const std::vector<TaskbarSurfaceSpec>& specs,
        std::vector<std::uint64_t>& outCreatedKeys
    );
    bool RecoverDevice(const std::vector<TaskbarSurfaceSpec>& specs);

    bool LoadEmbeddedRiverShaders();
    bool LoadRiverShaderFromFile(const std::filesystem::path& shaderPath);
    bool ReloadRiverShaderFromSource(std::string_view hlslSource, std::string_view sourceName);

    bool RenderRiverAll(const RenderFrame& frame, const AppConfig& config);
    bool RenderClearTransparentAll();
    bool RenderFrameBatch(const std::vector<SurfaceDrawCommand>& commands, const AppConfig& config);

    void FlushDebugMessages();

    [[nodiscard]] HANDLE SharedSurfaceHandle(std::uint64_t taskbarKey) const noexcept;
    [[nodiscard]] std::vector<TaskbarSurfaceSpec> CurrentSurfaceSpecs() const;
    [[nodiscard]] std::size_t SurfaceCount() const noexcept { return targets_.size(); }
    [[nodiscard]] bool IsDeviceLost() const noexcept { return deviceLost_; }
    [[nodiscard]] bool IsReady() const noexcept {
        return !deviceLost_ && device_ && context_ && !targets_.empty() && HasActiveShaders();
    }

private:
    struct SurfaceTarget {
        std::uint64_t taskbarKey = 0;
        bool isPrimary = false;
        UniqueHandle surfaceHandle;
        Microsoft::WRL::ComPtr<IDXGISwapChain1> swapChain;
        Microsoft::WRL::ComPtr<ID3D11RenderTargetView> rtv;
        std::uint32_t widthPx = 0;
        std::uint32_t heightPx = 0;
        float logicalWidth = 1536.0f;
        float logicalHeight = 48.0f;
    };

    bool CreateDeviceAndFactory();
    bool CreatePipelineResources();
    bool CreateSurfaceTarget(const TaskbarSurfaceSpec& spec, SurfaceTarget& outTarget);
    bool ResizeSurfaceTarget(SurfaceTarget& target, const TaskbarSurfaceSpec& spec);
    bool CreateRenderTargetView(IDXGISwapChain1* swapChain, Microsoft::WRL::ComPtr<ID3D11RenderTargetView>& outRtv);
    SurfaceTarget* FindTarget(std::uint64_t taskbarKey) noexcept;
    const SurfaceTarget* FindTarget(std::uint64_t taskbarKey) const noexcept;
    void NoteDeviceError(const char* stage, HRESULT hr);
    void ReleaseAllDeviceResources() noexcept;
    [[nodiscard]] bool HasActiveShaders() const noexcept;

    Microsoft::WRL::ComPtr<ID3D11Device> device_;
    Microsoft::WRL::ComPtr<ID3D11DeviceContext> context_;
    Microsoft::WRL::ComPtr<ID3D11InfoQueue> infoQueue_;
    Microsoft::WRL::ComPtr<IDXGIFactoryMedia> factoryMedia_;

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

    std::vector<SurfaceTarget> targets_;
};

} // namespace tintide::render
