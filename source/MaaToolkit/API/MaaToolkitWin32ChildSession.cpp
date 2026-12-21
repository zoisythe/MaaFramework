#include "MaaToolkit/Win32ChildSession/MaaToolkitWin32ChildSession.h"

#include <MaaFramework/Utility/MaaBuffer.h>

#include "MaaUtils/Logger.h"

#ifdef MAA_WITH_WIN32_CHILD_SESSION

#include <future>
#include <mutex>
#include <thread>

#include "Win32ChildSession/LastSession.h"
#include "Win32ChildSession/ProviderLaunch.h"

namespace cs = maa::toolkit::child_session;

namespace
{
std::mutex last_session_mutex;
cs::LastSession last_session;
} // namespace

struct MaaToolkitWin32ChildSession
{
    cs::LastSession identity;
    cs::Handle stop { CreateEventW(nullptr, TRUE, FALSE, nullptr) };
    std::thread apartment;

    ~MaaToolkitWin32ChildSession()
    {
        if (!apartment.joinable()) {
            return;
        }
        SetEvent(stop.get());
        apartment.join();
        std::lock_guard lock(last_session_mutex);
        last_session.release(this);
    }

    void run(std::promise<std::string> ready)
    {
        if (!cs::check_hr(OleInitialize(nullptr), "Initialize RDP apartment")) {
            ready.set_value({ });
            return;
        }
        OnScopeLeave([] { OleUninitialize(); });

        cs::ChildDesktop desktop;
        cs::ProviderLaunch provider;
        std::string descriptor;
        try {
            const auto executable = cs::provider_path();
            if (!executable.empty() && desktop.connect(executable, stop.get())) {
                descriptor = provider.start(executable, desktop, stop.get());
            }
        }
        catch (const std::exception& ex) {
            LogError << "Failed to start child-session Provider" << ex.what();
        }
        const bool started = !descriptor.empty();
        if (started) {
            identity = { this, desktop.session_id(), desktop.logon_time() };
        }
        ready.set_value(std::move(descriptor));
        if (!started) {
            return;
        }
        // The control needs an active STA message pump for the lifetime of its connection.
        while (cs::pump(stop.get(), 500) && desktop.connected()) {
        }
    }
};

#endif

MaaToolkitWin32ChildSession* MaaToolkitWin32ChildSessionStartProvider(MaaStringBuffer* connection)
{
    LogFunc;
    if (!connection || !MaaStringBufferClear(connection)) {
        return nullptr;
    }
#ifdef MAA_WITH_WIN32_CHILD_SESSION
    auto session = std::unique_ptr<MaaToolkitWin32ChildSession>(new (std::nothrow) MaaToolkitWin32ChildSession);
    if (!session || !cs::check_win32(session->stop != nullptr, "Create child-session stop event")) {
        return nullptr;
    }
    try {
        std::promise<std::string> ready;
        auto result = ready.get_future();
        session->apartment = std::thread(&MaaToolkitWin32ChildSession::run, session.get(), std::move(ready));
        const auto descriptor = result.get();
        if (!descriptor.empty() && MaaStringBufferSetEx(connection, descriptor.data(), descriptor.size())) {
            std::lock_guard lock(last_session_mutex);
            last_session = session->identity;
            return session.release();
        }
    }
    catch (const std::exception& ex) {
        LogError << "Failed to publish child-session connection" << ex.what();
    }
    return nullptr;
#else
    LogError << "Windows RDP child sessions are unavailable in this build";
    return nullptr;
#endif
}

void MaaToolkitWin32ChildSessionDestroy(MaaToolkitWin32ChildSession* session)
{
#ifdef MAA_WITH_WIN32_CHILD_SESSION
    delete session;
#else
    (void)session;
#endif
}

#ifdef MAA_WITH_WIN32_CHILD_SESSION
namespace
{
bool logoff(const cs::LastSession* expected)
{
    const auto child = cs::child_id();
    if (!child) {
        return false;
    }
    if (*child == cs::no_session) {
        WTSINFOW remaining { };
        return !expected || cs::session_info(expected->id, remaining, true) == S_FALSE;
    }
    if (expected && *child != expected->id) {
        return false;
    }
    DWORD parent = 0;
    if (!*child || !ProcessIdToSessionId(GetCurrentProcessId(), &parent) || *child == parent) {
        return false;
    }

    // WTS can retain a stale child ID or deny queries briefly during logoff.
    WTSINFOW info { };
    const auto queried = cs::session_info(*child, info, true);
    if (queried == S_FALSE) {
        return true;
    }
    if (expected && (!expected->matches(queried, info) || cs::child_id() != child)) {
        return false;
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
}
} // namespace
#endif

MaaBool MaaToolkitWin32ChildSessionLogoff(void)
{
#ifdef MAA_WITH_WIN32_CHILD_SESSION
    return logoff(nullptr);
#else
    return false;
#endif
}

MaaBool MaaToolkitWin32ChildSessionLogoffLast(void)
{
#ifdef MAA_WITH_WIN32_CHILD_SESSION
    auto reservation = cs::reserve_session();
    if (!reservation) {
        return false;
    }

    // Do not block Destroy on the WTS logoff confirmation.
    cs::LastSession expected;
    {
        std::lock_guard lock(last_session_mutex);
        if (!last_session.ready()) {
            return false;
        }
        expected = last_session;
    }
    if (!logoff(&expected)) {
        return false;
    }

    std::lock_guard lock(last_session_mutex);
    if (last_session == expected) {
        last_session = { };
    }
    return true;
#else
    return false;
#endif
}
