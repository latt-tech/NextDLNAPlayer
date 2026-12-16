#pragma once

#include "DlnaRenderer.h"

namespace app {

// ChromecastRenderer 与 DlnaRenderer 共享同一组回调接口
// 两个渲染器实例互斥：谁先收到 load/setUri 谁独占播放器
class ChromecastRenderer final {
public:
    explicit ChromecastRenderer(DlnaCallbacks callbacks);
    ~ChromecastRenderer();
    ChromecastRenderer(const ChromecastRenderer&) = delete;
    ChromecastRenderer& operator=(const ChromecastRenderer&) = delete;

    bool Start(const Settings& settings, std::wstring* error = nullptr);
    void Stop();
    void NotifyStateChanged();

private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};

} // namespace app
