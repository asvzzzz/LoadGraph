#include "theme.h"

#include <windows.h>
#include <wx/settings.h>

namespace
{
    // Palette cache. false = light scheme (safe default).
    bool g_dark = false;

    // Read the Windows app mode flag: 0 means dark apps are requested.
    bool ReadDarkFlag()
    {
        DWORD value = 1;
        DWORD size  = static_cast<DWORD>(sizeof(value));
        const LSTATUS rc = RegGetValueW(
            HKEY_CURRENT_USER,
            L"Software\\Microsoft\\Windows\\CurrentVersion\\Themes\\Personalize",
            L"AppsUseLightTheme",
            RRF_RT_REG_DWORD,
            nullptr,
            &value,
            &size);

        // Missing value (old OS / server) -> keep the light scheme.
        if (rc != ERROR_SUCCESS || size != sizeof(value))
            return false;

        return value == 0;
    }
}

bool Theme::Update()
{
    // Throttled: the GUI calls this on every one-second timer tick, and a
    // registry round trip per tick is wasted work for a setting that changes
    // rarely. GetTickCount64 is monotonic and cheap (no syscall).
    static constexpr ULONGLONG kRefreshMs = 5000;
    static ULONGLONG s_lastQuery = 0;

    const ULONGLONG now = GetTickCount64();
    if (s_lastQuery != 0 && now - s_lastQuery < kRefreshMs)
        return false;                 // cached: nothing can have changed
    s_lastQuery = now;

    const bool wasDark = g_dark;
    g_dark = ReadDarkFlag();
    return g_dark != wasDark;
}

bool Theme::IsDark()
{
    return g_dark;
}

wxColour Theme::Bg()
{
    return g_dark ? wxColour(32, 32, 32) : wxColour(240, 240, 240);
}

wxColour Theme::Card()
{
    return g_dark ? wxColour(43, 43, 43) : wxColour(255, 255, 255);
}

wxColour Theme::Text()
{
    return g_dark ? wxColour(255, 255, 255) : wxColour(32, 32, 32);
}

wxColour Theme::SubText()
{
    return g_dark ? wxColour(180, 180, 180) : wxColour(96, 96, 96);
}

wxColour Theme::Grid()
{
    // Visible but subtle grid lines on both light and dark backgrounds.
    return g_dark ? wxColour(85, 85, 85) : wxColour(220, 220, 220);
}

wxColour Theme::Border()
{
    return g_dark ? wxColour(90, 90, 90) : wxColour(220, 220, 220);
}
