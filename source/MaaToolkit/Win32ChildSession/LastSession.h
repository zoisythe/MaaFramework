#pragma once

#ifdef _WIN32

#include "MaaToolkit/MaaToolkitDef.h"
#include "MaaUtils/SafeWindows.hpp"
#include <wtsapi32.h>

namespace maa::toolkit::child_session
{
struct LastSession
{
    const MaaToolkitWin32ChildSession* owner = nullptr;
    DWORD id = 0;
    LONGLONG logon = 0;

    bool operator==(const LastSession&) const = default;

    void release(const MaaToolkitWin32ChildSession* session)
    {
        if (owner == session) {
            owner = nullptr;
        }
    }

    bool ready() const { return !owner && id && id != WTS_CURRENT_SESSION && logon > 0; }

    bool matches(HRESULT status, const WTSINFOW& info) const
    {
        return status == S_OK && info.SessionId == id && info.LogonTime.QuadPart == logon && info.State == WTSDisconnected;
    }
};
} // namespace maa::toolkit::child_session

#endif
