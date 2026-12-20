#include "render/shader_watcher.hpp"

#include "core/logger.hpp"

namespace tintide::render {

bool ShaderWatcher::Start(const std::filesystem::path& shaderPath, ReloadCallback onReload) {
    Stop();
    shaderPath_ = shaderPath;
    const std::string displayPath = Logger::WideToUtf8(shaderPath_.wstring());

    if (!onReload) {
        LogError("ShaderWatcher", "Null reload callback for '" + displayPath + "'.");
        return false;
    }

    return watcher_.Start(
        shaderPath_,
        [displayPath, cb = std::move(onReload)](const std::string& content) {
            LogInfo("ShaderWatcher", "Detected change in '" + displayPath + "'; compiling updated shader...");
            if (!cb(content, displayPath)) {
                LogWarn(
                    "ShaderWatcher",
                    "Hot-reload of '" + displayPath + "' failed; previous valid shader remains active."
                );
            }
        },
        80u
    );
}

void ShaderWatcher::Stop() {
    watcher_.Stop();
}

} // namespace tintide::render
