#pragma once
#include "capture.h"

namespace yg {

class PinWindow;

class PinManager {
public:
    PinManager();
    ~PinManager();
    PinManager(const PinManager&) = delete;
    PinManager& operator=(const PinManager&) = delete;

    bool createPin(HINSTANCE hInst, const ImageBuffer& img, POINT screenPos,
                   std::function<void(const wchar_t*, const wchar_t*)> onNotify);
    void removePin(PinWindow* pin);
    void toggleAllVisible();
    void disableAllClickThrough();
    void closeAll();
    void setOnAllClosed(std::function<void()> cb) { onAllClosed_ = std::move(cb); }

    bool hasAny() const { return !pins_.empty(); }
    bool isHidden() const { return hidden_; }
    bool hasClickThrough() const;

private:
    std::vector<std::unique_ptr<PinWindow>> pins_;
    std::function<void()> onAllClosed_;
    bool hidden_ = false;
};

} // namespace yg
