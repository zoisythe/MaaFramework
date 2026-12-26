#include "MaaToolkit/Win32ChildSession/MaaToolkitWin32ChildSession.h"

#include <MaaFramework/Utility/MaaBuffer.h>

#include "MaaUtils/Logger.h"

#ifdef MAA_WITH_WIN32_CHILD_SESSION

#include <atomic>
#include <thread>

#include "MaaUtils/ScopeLeave.hpp"
#include "Win32ChildSession/ProviderLaunch.h"

namespace cs = maa::toolkit::child_session;

struct MaaToolkitWin32ChildSession
{
    cs::Handle stop { CreateEventW(nullptr, TRUE, FALSE, nullptr) };
    cs::Handle ready { CreateEventW(nullptr, TRUE, FALSE, nullptr) };
    cs::Handle finished { CreateEventW(nullptr, TRUE, FALSE, nullptr) };
    HANDLE worker = nullptr;
    std::string descriptor;

    ~MaaToolkitWin32ChildSession()
    {
        if (worker) {
            SetEvent(stop.get());
            HANDLE handles[] = { finished.get(), worker };
            WaitForMultipleObjects(2, handles, FALSE, INFINITE);
        }
    }

    void run(cs::ChildDesktop& desktop)
    {
        cs::ProviderLaunch provider;
        const auto path = cs::provider_path();
        if (path.empty() || !desktop.connect(path, stop.get())) {
            return;
        }
        descriptor = provider.start(path, desktop, stop.get());
        if (descriptor.empty()) {
            return;
        }
        SetEvent(ready.get());
        while (cs::pump(stop.get(), 500) && desktop.connected()) {
        }
    }
};

namespace
{
// Recreating the RDP control leaves internal threads behind. Keep one control on its
// original STA, including while idle. Only one child desktop can be active at a time.
class RdpApartment
{
public:
    bool start(MaaToolkitWin32ChildSession& session)
    {
        if (!wake_ || !session.stop || !session.ready || !session.finished) {
            return false;
        }
        MaaToolkitWin32ChildSession* idle = nullptr;
        if (!request_.compare_exchange_strong(idle, &session)) {
            LogError << "Another Toolkit client owns the child session";
            return false;
        }
        if (!SetEvent(wake_.get())) {
            request_ = nullptr;
            return false;
        }
        session.worker = thread_.native_handle();
        HANDLE handles[] = { session.ready.get(), session.finished.get(), session.worker };
        const auto result = WaitForMultipleObjects(3, handles, FALSE, INFINITE);
        if (result == WAIT_OBJECT_0 + 2) {
            request_ = nullptr;
            LogError << "RDP apartment exited before startup completed";
        }
        return result == WAIT_OBJECT_0;
    }

private:
    void run()
    {
        if (!cs::check_hr(OleInitialize(nullptr), "Initialize RDP apartment")) {
            return;
        }
        OnScopeLeave([] { OleUninitialize(); });
        cs::ChildDesktop desktop;
        for (;;) {
            while (cs::pump(wake_.get(), INFINITE)) {
            }
            if (WaitForSingleObject(wake_.get(), 0) != WAIT_OBJECT_0) {
                return;
            }
            ResetEvent(wake_.get());
            auto* session = request_.load();
            try {
                session->run(desktop);
            }
            catch (const std::exception& ex) {
                LogError << "Child-session Provider failed" << ex.what();
            }
            desktop.reset();
            request_ = nullptr;
            SetEvent(session->finished.get());
        }
    }

    cs::Handle wake_ { CreateEventW(nullptr, TRUE, FALSE, nullptr) };
    std::atomic<MaaToolkitWin32ChildSession*> request_ { nullptr };
    std::thread thread_ { &RdpApartment::run, this };
};

RdpApartment* create_apartment()
{
    // The STA may outlive every API handle. Never join it under the DLL loader lock.
    static const wchar_t anchor = 0;
    HMODULE module = nullptr;
    if (!cs::check_win32(
            GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN, &anchor, &module),
            "Pin MaaToolkit for the RDP apartment")) {
        return nullptr;
    }
    return new RdpApartment;
}
} // namespace
#endif

MaaToolkitWin32ChildSession* MaaToolkitWin32ChildSessionStartProvider(MaaStringBuffer* connection)
{
    if (!connection || !MaaStringBufferClear(connection)) {
        return nullptr;
    }
#ifdef MAA_WITH_WIN32_CHILD_SESSION
    try {
        auto session = std::make_unique<MaaToolkitWin32ChildSession>();
        static auto* apartment = create_apartment();
        if (!apartment || !apartment->start(*session)) {
            return nullptr;
        }
        const auto descriptor = std::move(session->descriptor);
        if (MaaStringBufferSetEx(connection, descriptor.data(), descriptor.size())) {
            return session.release();
        }
    }
    catch (const std::exception& ex) {
        LogError << "Failed to start child-session Provider" << ex.what();
    }
    MaaStringBufferClear(connection);
#else
    LogError << "Windows RDP child sessions are unavailable in this build";
#endif
    return nullptr;
}

void MaaToolkitWin32ChildSessionDestroy(MaaToolkitWin32ChildSession* session)
{
#ifdef MAA_WITH_WIN32_CHILD_SESSION
    delete session;
#else
    (void)session;
#endif
}

MaaBool MaaToolkitWin32ChildSessionLogoff(void)
{
#ifdef MAA_WITH_WIN32_CHILD_SESSION
    const auto child = cs::child_id();
    if (!child) {
        return false;
    }
    if (*child == cs::no_session) {
        return true;
    }
    DWORD parent = 0;
    if (!*child || !ProcessIdToSessionId(GetCurrentProcessId(), &parent) || *child == parent) {
        return false;
    }

    // WTS can retain a stale child ID or deny queries briefly during logoff.
    WTSINFOW info { };
    if (cs::session_info(*child, info, true) == S_FALSE) {
        return true;
    }
    const auto logon = info.LogonTime.QuadPart;
    if (!WTSLogoffSession(WTS_CURRENT_SERVER_HANDLE, *child, FALSE)) {
        const auto error = GetLastError();
        if (error != ERROR_CTX_WINSTATION_NOT_FOUND && error != ERROR_FILE_NOT_FOUND) {
            LogError << "WTSLogoffSession" << VAR(error);
            return false;
        }
        return true;
    }
    const auto deadline = GetTickCount64() + 15000;
    while (GetTickCount64() < deadline) {
        Sleep(100);
        const auto status = cs::session_info(*child, info, true);
        if (status == S_FALSE || (status == S_OK && logon && info.LogonTime.QuadPart && info.LogonTime.QuadPart != logon)) {
            return true;
        }
        if (FAILED(status) && status != E_PENDING) {
            return false;
        }
    }
    LogWarn << "Could not confirm child desktop logoff" << VAR(*child);
    return false;
#else
    return false;
#endif
}
