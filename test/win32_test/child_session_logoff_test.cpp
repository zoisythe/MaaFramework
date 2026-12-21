#include "Win32ChildSession/LastSession.h"

#include <cstdlib>
#include <iostream>

using maa::toolkit::child_session::LastSession;

// Only handle identity matters. These tests never open or log off a Windows desktop.
struct MaaToolkitWin32ChildSession
{
};

void check(bool condition, const char* scenario)
{
    if (!condition) {
        std::cerr << scenario << '\n';
        std::exit(1);
    }
}

int main()
{
    MaaToolkitWin32ChildSession old, current;
    LastSession last { &current, 7, 123 };
    check(!LastSession { }.ready(), "No successful startup");
    check(!LastSession { nullptr, WTS_CURRENT_SESSION, 123 }.ready(), "Invalid child ID");
    check(!LastSession { nullptr, 7, 0 }.ready(), "Unknown logon time");
    check(!last.ready(), "Handle still live");
    last.release(&old);
    check(!last.ready(), "Releasing an older handle must not release the latest one");
    last.release(&current);
    check(last.ready(), "Latest handle destroyed");

    WTSINFOW info { };
    info.SessionId = 7;
    info.LogonTime.QuadPart = 123;
    info.State = WTSDisconnected;
    check(last.matches(S_OK, info), "Same disconnected session");
    check(!last.matches(E_PENDING, info), "Transient access denial");
    check(!last.matches(E_FAIL, info), "Failed query");
    info.State = WTSActive;
    check(!last.matches(S_OK, info), "Reconnected session");
    info.State = WTSConnectQuery;
    check(!last.matches(S_OK, info), "Reconnecting session");
    info.State = WTSDisconnected;
    info.SessionId = 8;
    check(!last.matches(S_OK, info), "Different session");
    info.SessionId = 7;
    info.LogonTime.QuadPart = 456;
    check(!last.matches(S_OK, info), "Reused session ID");
}
