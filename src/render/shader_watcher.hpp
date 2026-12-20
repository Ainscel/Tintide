#pragma once

#include "core/file_watcher.hpp"

#include <filesystem>
#include <functional>
#include <string_view>

namespace tintide::render {

// Watches shaders/river.hlsl and invokes a hot-reload callback (~80ms debounce).
class ShaderWatcher {
public:
    using ReloadCallback = std::function<bool(std::string_view hlslSource, std::string_view sourceName)>;

    ShaderWatcher() = default;
    ~ShaderWatcher() { Stop(); }

    ShaderWatcher(const ShaderWatcher&) = delete;
    ShaderWatcher& operator=(const ShaderWatcher&) = delete;

    bool Start(const std::filesystem::path& shaderPath, ReloadCallback onReload);
    void Stop();

    [[nodiscard]] const std::filesystem::path& ShaderPath() const noexcept { return shaderPath_; }

private:
    std::filesystem::path shaderPath_;
    FileWatcher watcher_;
};

} // namespace tintide::render
