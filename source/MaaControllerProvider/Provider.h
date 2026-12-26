#pragma once

#include <mutex>
#include <string>

#include "MaaControlUnit/ControlUnitAPI.h"
#include "ProviderListener.h"
#include "Utils/Win32SharedImage.hpp"

namespace maa_provider
{
class Launcher
{
public:
    explicit Launcher(HANDLE pipe)
        : pipe_(pipe)
    {
    }

    bool attached() const { return pipe_ != INVALID_HANDLE_VALUE; }

    bool stopped();
    maa::win32::SharedImage take_image(const std::string& id);

private:
    HANDLE pipe_;
    std::mutex mutex_;
    maa::win32::SharedImage::Handle mapping_;
};

bool can_capture_desktop(MAA_CTRL_UNIT_NS::Win32ControlUnitAPI& unit);

bool serve(
    std::unique_ptr<ProviderListener> transport,
    MAA_CTRL_UNIT_NS::Win32ControlUnitAPI& unit,
    const std::string& token,
    const std::string& desktop_uuid,
    Launcher& launcher,
    const std::string& image_id);
}
