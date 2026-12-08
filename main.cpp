// Lilpray Notch Lite - native C++ (Win32 + GDI+ + C++/WinRT), no external libraries.
// Design follows Nusa (https://rama2555.github.io/nusa/): black notch #000000,
// 420x140 expanded (radius 32), 320x40 collapsed, Segoe UI Variable Text,
// green ring #30C759, white progress bar. Only two features: clock + Now Playing.
// Build: cl.exe /nologo /EHsc /std:c++17 /O2 /MT /DUNICODE /D_UNICODE main.cpp
//   /link /SUBSYSTEM:WINDOWS windowsapp.lib gdiplus.lib user32.lib gdi32.lib
//   shell32.lib ole32.lib advapi32.lib
// Requires Windows 10 17763+ to run (SMTC), Windows SDK 10.0.19041+ to build
// (AppInfo::GetFromAppUserModelId). No installer, no account, no network.

#define WINVER 0x0A00
#define _WIN32_WINNT 0x0A00
#define NTDDI_VERSION 0x0A000000
// NOMINMAX: windows.h defines max()/min() macros that break std::max/std::min
// (MSVC error C2589 at every std::max/std::min call site).
#define NOMINMAX
#define WIN32_LEAN_AND_MEAN
// C++/WinRT in C++17 mode pulls in <experimental/coroutine>; MSVC 14.52
// rejects it with STL1011 (C2338) unless this is defined.
#define _SILENCE_EXPERIMENTAL_COROUTINE_DEPRECATION_WARNINGS

#include <windows.h>
#include <windowsx.h>
#include <shellapi.h>
#include <objidl.h>
#include <gdiplus.h>
#include <winrt/Windows.Foundation.h>
#include <winrt/Windows.Media.Control.h>
#include <winrt/Windows.Storage.Streams.h>
#include <winrt/Windows.ApplicationModel.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <cwchar>
#include <cwctype>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#pragma comment(lib, "windowsapp.lib")
#pragma comment(lib, "gdiplus.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "advapi32.lib")

namespace smtc = winrt::Windows::Media::Control;
namespace streams = winrt::Windows::Storage::Streams;

// ---------------------------------------------------------------- constants
constexpr wchar_t kWindowClass[] = L"LilprayNotchLite";
constexpr wchar_t kAppName[] = L"LilprayNotchLite";
constexpr wchar_t kRunKey[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";

constexpr int kCollapsedW = 320;  // logical px, Nusa-style compact pill
constexpr int kCollapsedH = 40;
constexpr int kExpandedW = 420;   // Nusa Music mode
constexpr int kExpandedH = 140;
constexpr int kExpandedRadius = 32;  // Nusa corner radius
constexpr int kAnimDurationMs = 300;  // spring-like, ~250-350 ms
constexpr int kCollapseDelayMs = 1500;

constexpr UINT kTimerUi = 1;        // clock / equalizer / progress repaint
constexpr UINT kTimerAnim = 2;      // expand/collapse interpolation
constexpr UINT kTimerCollapse = 3;  // one-shot, mouse-leave delay

constexpr UINT kTrayMsg = WM_USER + 1;
constexpr UINT kMediaUpdatedMsg = WM_USER + 2;
constexpr int kTrayIconId = 1;
constexpr int kMenuStartup = 1001;
constexpr int kMenuExit = 1002;

// ---------------------------------------------------------------- state
struct MediaState {
    bool hasSession = false;
    bool isPlaying = false;
    std::wstring title;
    std::wstring artist;
    std::wstring album;
    std::wstring sourceApp;  // friendly app name, e.g. "Spotify"
    double positionSec = 0.0;
    double durationSec = 0.0;
    std::chrono::steady_clock::time_point updatedAt =
        std::chrono::steady_clock::now();
    std::shared_ptr<Gdiplus::Bitmap> artwork;  // decoded thumbnail, may be null
    std::wstring artworkKey;  // title + artist + album, for cache invalidation
};

static HWND g_hwnd = nullptr;
static ULONG_PTR g_gdiplusToken = 0;
static bool g_expanded = false;
static bool g_hovering = false;
static bool g_animating = false;
static bool g_animTargetExpanded = false;
static int g_currentW = kCollapsedW;  // logical size, updated on every resize
static int g_currentH = kCollapsedH;
static int g_animFromW = kCollapsedW;
static int g_animFromH = kCollapsedH;
static ULONGLONG g_animStartMs = 0;
static ULONGLONG g_hoverSuppressUntilMs = 0;  // after click-collapse, ignore hover
static int g_frame = 0;  // increments every UI tick, drives equalizer animation

static std::mutex g_mediaMutex;
static MediaState g_media;
static std::atomic<bool> g_stopWorker{false};
static std::thread g_workerThread;

// Button hit rects in client (device) pixels, recomputed on every paint.
static Gdiplus::RectF g_btnPrev;
static Gdiplus::RectF g_btnPlay;
static Gdiplus::RectF g_btnNext;

// ---------------------------------------------------------------- helpers
static float DpiScale() {
    if (g_hwnd == nullptr) return 1.0f;
    const UINT dpi = GetDpiForWindow(g_hwnd);
    return dpi != 0 ? static_cast<float>(dpi) / 96.0f : 1.0f;
}
static float ScaleF(float v) { return v * DpiScale(); }
static int ScaleI(int v) {
    return static_cast<int>(std::lround(static_cast<double>(v) * DpiScale()));
}

static std::wstring FormatClockHHMM(const SYSTEMTIME& st) {
    wchar_t buf[16];
    swprintf_s(buf, L"%02d:%02d", st.wHour, st.wMinute);
    return buf;
}
static std::wstring FormatClockHHMMSS(const SYSTEMTIME& st) {
    wchar_t buf[16];
    swprintf_s(buf, L"%02d:%02d:%02d", st.wHour, st.wMinute, st.wSecond);
    return buf;
}

// Nusa header date, English short form: "Fri 20 Nov 2026".
static std::wstring FormatDateShort(const SYSTEMTIME& st) {
    static const wchar_t* kDays[] = {L"Sun", L"Mon", L"Tue", L"Wed",
                                     L"Thu", L"Fri", L"Sat"};
    static const wchar_t* kMonths[] = {L"Jan", L"Feb", L"Mar", L"Apr",
                                       L"May", L"Jun", L"Jul", L"Aug",
                                       L"Sep", L"Oct", L"Nov", L"Dec"};
    const wchar_t* day = (st.wDayOfWeek < 7) ? kDays[st.wDayOfWeek] : L"";
    const wchar_t* month =
        (st.wMonth >= 1 && st.wMonth <= 12) ? kMonths[st.wMonth - 1] : L"";
    wchar_t buf[32];
    swprintf_s(buf, L"%s %02d %s %04d", day, st.wDay, month, st.wYear);
    return buf;
}

// "03:13" or "1:03:13" for durations >= 1 hour. Negative form is "-01:03".
static std::wstring FormatDuration(double seconds, bool asRemaining) {
    if (seconds < 0.0 || seconds > 24.0 * 3600.0) seconds = 0.0;
    const long total = static_cast<long>(std::llround(seconds));
    const long h = total / 3600;
    const long m = (total % 3600) / 60;
    const long s = total % 60;
    wchar_t buf[32];
    if (h > 0) {
        swprintf_s(buf, L"%s%ld:%02ld:%02ld", asRemaining ? L"-" : L"", h, m, s);
    } else {
        swprintf_s(buf, L"%s%02ld:%02ld", asRemaining ? L"-" : L"", m, s);
    }
    return buf;
}

static std::wstring ToLower(std::wstring s) {
    for (auto& c : s) c = static_cast<wchar_t>(towlower(c));
    return s;
}
static bool Contains(const std::wstring& hay, const wchar_t* needle) {
    return hay.find(needle) != std::wstring::npos;
}

// GDI+ has no FillRoundedRectangle; build the path from arcs and lines.
static void AddRoundedRectPath(Gdiplus::GraphicsPath& path,
                               const Gdiplus::RectF& rc, float radius) {
    const float r = std::max(0.0f, std::min(radius, std::min(rc.Width, rc.Height) / 2.0f));
    path.Reset();
    if (r <= 0.0f) {
        path.AddRectangle(rc);
        return;
    }
    path.AddArc(rc.X, rc.Y, r * 2.0f, r * 2.0f, 180.0f, 90.0f);
    path.AddArc(rc.GetRight() - r * 2.0f, rc.Y, r * 2.0f, r * 2.0f, 270.0f, 90.0f);
    path.AddArc(rc.GetRight() - r * 2.0f, rc.GetBottom() - r * 2.0f, r * 2.0f,
                r * 2.0f, 0.0f, 90.0f);
    path.AddArc(rc.X, rc.GetBottom() - r * 2.0f, r * 2.0f, r * 2.0f, 90.0f, 90.0f);
    path.CloseFigure();
}
static void FillRoundedRect(Gdiplus::Graphics& g, const Gdiplus::RectF& rc,
                            float radius, Gdiplus::Brush& brush) {
    Gdiplus::GraphicsPath path;
    AddRoundedRectPath(path, rc, radius);
    g.FillPath(&brush, &path);
}

// "Segoe UI Variable Text" first (Nusa font stack), "Segoe UI" as fallback.
static std::unique_ptr<Gdiplus::Font> MakeFont(float sizePx, bool bold) {
    const int style = bold ? Gdiplus::FontStyleBold : Gdiplus::FontStyleRegular;
    auto font = std::make_unique<Gdiplus::Font>(L"Segoe UI Variable Text", sizePx,
                                                style, Gdiplus::UnitPixel);
    if (font->GetLastStatus() != Gdiplus::Ok) {
        font = std::make_unique<Gdiplus::Font>(L"Segoe UI", sizePx, style,
                                               Gdiplus::UnitPixel);
    }
    return font;
}
static float MeasureTextWidth(Gdiplus::Graphics& g, Gdiplus::Font* font,
                              const std::wstring& text) {
    Gdiplus::RectF bounds;
    g.MeasureString(text.c_str(), -1, font, Gdiplus::PointF(0.0f, 0.0f), &bounds);
    return bounds.Width;
}

// Spring-like ease-out-back, approximating cubic-bezier(.34,1.32,.5,1).
static double EaseOutBack(double t) {
    const double c1 = 1.70158;
    const double c3 = c1 + 1.0;
    const double u = t - 1.0;
    return 1.0 + c3 * u * u * u + c1 * u * u;
}

// ---------------------------------------------------------------- SMTC
// All WinRT calls run on the worker thread only. The UI thread never calls
// .get() on a WinRT async operation (that can deadlock an STA UI thread).
// Every SMTC call is wrapped in try/catch(winrt::hresult_error); a missing
// session or a failing app is an empty state, never a crash or an error popup.

static std::wstring FriendlyAppName(const winrt::hstring& aumid) {
    if (aumid.empty()) return std::wstring();
    // Packaged apps: resolve the real display name (Spotify, Apple Music...).
    try {
        auto info =
            winrt::Windows::ApplicationModel::AppInfo::GetFromAppUserModelId(aumid);
        if (info) {
            auto display = info.DisplayInfo();
            if (display) {
                const winrt::hstring name = display.DisplayName();
                if (!name.empty()) return std::wstring(name.c_str());
            }
        }
    } catch (...) {
        // Non-packaged apps (Chrome, VLC, classic Win32) have no AppInfo.
    }
    // Fallback: known AUMIDs, then a cleaned-up AUMID.
    const std::wstring lower = ToLower(std::wstring(aumid.c_str()));
    if (Contains(lower, L"spotify")) return L"Spotify";
    if (Contains(lower, L"applemusic")) return L"Apple Music";
    if (Contains(lower, L"chrome")) return L"Chrome";
    if (Contains(lower, L"msedge") || Contains(lower, L"edge")) return L"Microsoft Edge";
    if (Contains(lower, L"vlc")) return L"VLC";
    if (Contains(lower, L"zunemusic")) return L"Windows Media Player";
    if (Contains(lower, L"foobar")) return L"foobar2000";
    if (Contains(lower, L"aimp")) return L"AIMP";
    std::wstring id(aumid.c_str());
    const size_t dot = id.find_last_of(L'.');
    if (dot != std::wstring::npos && dot + 1 < id.size()) id = id.substr(dot + 1);
    const size_t under = id.find(L'_');
    if (under != std::wstring::npos) id = id.substr(0, under);
    return id;
}

static std::shared_ptr<Gdiplus::Bitmap> DecodeArtwork(
    const smtc::GlobalSystemMediaTransportControlsSessionMediaProperties& props) {
    try {
        auto thumbRef = props.Thumbnail();
        if (!thumbRef) return nullptr;
        auto stream = thumbRef.OpenReadAsync().get();
        if (!stream) return nullptr;
        const uint64_t size = stream.Size();
        if (size == 0 || size > 8ull * 1024ull * 1024ull) return nullptr;
        streams::DataReader reader(stream);
        reader.LoadAsync(static_cast<uint32_t>(size)).get();
        if (reader.UnconsumedBufferLength() < size) return nullptr;
        std::vector<uint8_t> bytes(static_cast<size_t>(size));
        reader.ReadBytes(winrt::array_view<uint8_t>(bytes));

        HGLOBAL hGlobal = GlobalAlloc(GMEM_MOVEABLE, bytes.size());
        if (!hGlobal) return nullptr;
        void* locked = GlobalLock(hGlobal);
        if (!locked) {
            GlobalFree(hGlobal);
            return nullptr;
        }
        memcpy(locked, bytes.data(), bytes.size());
        GlobalUnlock(hGlobal);
        IStream* comStream = nullptr;
        if (FAILED(CreateStreamOnHGlobal(hGlobal, TRUE, &comStream)) || !comStream) {
            GlobalFree(hGlobal);
            return nullptr;
        }
        std::unique_ptr<Gdiplus::Image> image(
            Gdiplus::Image::FromStream(comStream, FALSE));
        if (!image || image->GetLastStatus() != Gdiplus::Ok) {
            comStream->Release();
            return nullptr;
        }
        const UINT w = image->GetWidth();
        const UINT h = image->GetHeight();
        if (w == 0 || h == 0) {
            comStream->Release();
            return nullptr;
        }
        auto bitmap = std::make_shared<Gdiplus::Bitmap>(
            w, h, PixelFormat32bppARGB);
        {
            Gdiplus::Graphics g(bitmap.get());
            g.DrawImage(image.get(), 0, 0, static_cast<INT>(w), static_cast<INT>(h));
        }
        comStream->Release();
        return bitmap;
    } catch (...) {
        return nullptr;  // artwork is best-effort; the placeholder is drawn instead
    }
}

static void PublishMedia(const MediaState& next) {
    {
        std::lock_guard<std::mutex> lock(g_mediaMutex);
        g_media = next;
    }
    if (g_hwnd != nullptr) PostMessageW(g_hwnd, kMediaUpdatedMsg, 0, 0);
}

static void PollMediaOnce(smtc::GlobalSystemMediaTransportControlsSessionManager& manager,
                          std::wstring& lastArtworkKey,
                          std::shared_ptr<Gdiplus::Bitmap>& lastArtwork) {
    MediaState next;
    next.updatedAt = std::chrono::steady_clock::now();
    try {
        if (!manager) {
            manager = smtc::GlobalSystemMediaTransportControlsSessionManager::RequestAsync().get();
        }
        if (!manager) {
            PublishMedia(next);
            return;
        }
        auto session = manager.GetCurrentSession();
        if (!session) {
            lastArtworkKey.clear();
            lastArtwork.reset();
            PublishMedia(next);
            return;
        }
        auto props = session.TryGetMediaPropertiesAsync().get();
        if (!props) {
            lastArtworkKey.clear();
            lastArtwork.reset();
            PublishMedia(next);
            return;
        }
        next.hasSession = true;
        next.title = std::wstring(props.Title().c_str());
        next.artist = std::wstring(props.Artist().c_str());
        // NOTE: the WinRT property is AlbumTitle(), not Album().
        next.album = std::wstring(props.AlbumTitle().c_str());
        next.sourceApp = FriendlyAppName(session.SourceAppUserModelId());

        auto playback = session.GetPlaybackInfo();
        if (playback) {
            next.isPlaying =
                playback.PlaybackStatus() ==
                smtc::GlobalSystemMediaTransportControlsSessionPlaybackStatus::Playing;
        }
        auto timeline = session.GetTimelineProperties();
        if (timeline) {
            next.positionSec =
                static_cast<double>(timeline.Position().count()) / 10000000.0;
            next.durationSec =
                static_cast<double>(timeline.EndTime().count()) / 10000000.0;
            if (next.durationSec < 0.0) next.durationSec = 0.0;
            if (next.positionSec < 0.0) next.positionSec = 0.0;
            if (next.durationSec > 0.0 && next.positionSec > next.durationSec) {
                next.positionSec = next.durationSec;
            }
        }
        // Artwork is fetched only when the track changes, then cached.
        next.artworkKey = next.title + L"\n" + next.artist + L"\n" + next.album;
        if (next.artworkKey != lastArtworkKey) {
            lastArtworkKey = next.artworkKey;
            lastArtwork = DecodeArtwork(props);
        }
        next.artwork = lastArtwork;
        PublishMedia(next);
    } catch (const winrt::hresult_error&) {
        // Transient SMTC failure: report an empty state, retry next poll.
        lastArtworkKey.clear();
        lastArtwork.reset();
        PublishMedia(MediaState{});
    } catch (...) {
        lastArtworkKey.clear();
        lastArtwork.reset();
        PublishMedia(MediaState{});
    }
}

static void MediaWorkerMain() {
    try {
        winrt::init_apartment(winrt::apartment_type::multi_threaded);
    } catch (...) {
        return;  // without an apartment WinRT cannot run; UI keeps the clock
    }
    smtc::GlobalSystemMediaTransportControlsSessionManager manager{nullptr};
    std::wstring lastArtworkKey;
    std::shared_ptr<Gdiplus::Bitmap> lastArtwork;
    while (!g_stopWorker.load()) {
        PollMediaOnce(manager, lastArtworkKey, lastArtwork);
        for (int i = 0; i < 10 && !g_stopWorker.load(); ++i) Sleep(100);
    }
}

enum class MediaCommand { Toggle, Next, Previous };

static void SendMediaCommandAsync(MediaCommand command) {
    // Fresh manager/session lookup on a background thread; never .get() on UI.
    std::thread([command]() {
        try {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
            auto manager =
                smtc::GlobalSystemMediaTransportControlsSessionManager::RequestAsync().get();
            if (!manager) return;
            auto session = manager.GetCurrentSession();
            if (!session) return;
            switch (command) {
                case MediaCommand::Toggle:
                    session.TryTogglePlayPauseAsync().get();
                    break;
                case MediaCommand::Next:
                    session.TrySkipNextAsync().get();
                    break;
                case MediaCommand::Previous:
                    session.TrySkipPreviousAsync().get();
                    break;
            }
        } catch (...) {
            // A command that the current app rejects is silently ignored.
        }
    }).detach();
}

// ---------------------------------------------------------------- startup / tray
static std::wstring GetExePath() {
    wchar_t buf[MAX_PATH];
    const DWORD len = GetModuleFileNameW(nullptr, buf, MAX_PATH);
    return len > 0 ? std::wstring(buf, len) : std::wstring();
}

static bool IsStartupEnabled() {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_READ, &key) != ERROR_SUCCESS) {
        return false;
    }
    wchar_t value[MAX_PATH + 2] = {};
    DWORD size = sizeof(value);
    DWORD type = 0;
    const LONG rc = RegQueryValueExW(key, kAppName, nullptr, &type,
                                     reinterpret_cast<BYTE*>(value), &size);
    RegCloseKey(key);
    if (rc != ERROR_SUCCESS || type != REG_SZ) return false;
    const std::wstring expected = L"\"" + GetExePath() + L"\"";
    return std::wstring(value) == expected;
}

static bool SetStartupEnabled(bool enable) {
    if (!enable) {
        HKEY key = nullptr;
        if (RegOpenKeyExW(HKEY_CURRENT_USER, kRunKey, 0, KEY_SET_VALUE, &key) !=
            ERROR_SUCCESS) {
            return false;
        }
        const LONG rc = RegDeleteValueW(key, kAppName);
        RegCloseKey(key);
        return rc == ERROR_SUCCESS || rc == ERROR_FILE_NOT_FOUND;
    }
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kRunKey, 0, nullptr, 0, KEY_SET_VALUE,
                        nullptr, &key, nullptr) != ERROR_SUCCESS) {
        return false;
    }
    const std::wstring quoted = L"\"" + GetExePath() + L"\"";
    const LONG rc = RegSetValueExW(key, kAppName, 0, REG_SZ,
                                   reinterpret_cast<const BYTE*>(quoted.c_str()),
                                   static_cast<DWORD>((quoted.size() + 1) * sizeof(wchar_t)));
    RegCloseKey(key);
    return rc == ERROR_SUCCESS;
}

static bool AddTrayIcon() {
    NOTIFYICONDATAW data{};
    data.cbSize = sizeof(data);
    data.hWnd = g_hwnd;
    data.uID = kTrayIconId;
    data.uFlags = NIF_MESSAGE | NIF_ICON | NIF_TIP;
    data.uCallbackMessage = kTrayMsg;
    data.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wcscpy_s(data.szTip, L"Lilpray Notch Lite");
    return Shell_NotifyIconW(NIM_ADD, &data) != FALSE;
}
static void RemoveTrayIcon() {
    NOTIFYICONDATAW data{};
    data.cbSize = sizeof(data);
    data.hWnd = g_hwnd;
    data.uID = kTrayIconId;
    Shell_NotifyIconW(NIM_DELETE, &data);
}

static void ShowTrayMenu() {
    HMENU menu = CreatePopupMenu();
    if (!menu) return;
    const bool enabled = IsStartupEnabled();
    AppendMenuW(menu, MF_STRING | (enabled ? MF_CHECKED : MF_UNCHECKED),
                kMenuStartup, L"Jalankan saat startup");
    AppendMenuW(menu, MF_STRING, kMenuExit, L"Keluar");
    POINT pt{};
    GetCursorPos(&pt);
    SetForegroundWindow(g_hwnd);
    const int cmd = TrackPopupMenu(menu, TPM_RIGHTBUTTON | TPM_RETURNCMD | TPM_NONOTIFY,
                                   pt.x, pt.y, 0, g_hwnd, nullptr);
    DestroyMenu(menu);
    if (cmd == kMenuStartup) {
        if (!SetStartupEnabled(!IsStartupEnabled())) {
            MessageBoxW(g_hwnd, L"Tidak bisa mengubah pengaturan startup.",
                        L"Lilpray Notch Lite", MB_OK | MB_ICONWARNING);
        }
    } else if (cmd == kMenuExit) {
        DestroyWindow(g_hwnd);
    }
}

// ---------------------------------------------------------------- layout / animation
static void ResizeWindow(int logicalW, int logicalH) {
    if (g_hwnd == nullptr) return;
    g_currentW = logicalW;
    g_currentH = logicalH;
    const int w = ScaleI(logicalW);
    const int h = ScaleI(logicalH);
    const int screenW = GetSystemMetrics(SM_CXSCREEN);  // primary monitor, v1
    int x = (screenW - w) / 2;
    if (x < 0) x = 0;
    const int y = ScaleI(6);
    SetWindowPos(g_hwnd, HWND_TOPMOST, x, y, w, h, SWP_NOACTIVATE);
    // True rounded corners (radius 32 expanded, half-height collapsed).
    const int radius = std::min(ScaleI(kExpandedRadius), h / 2);
    HRGN region = CreateRoundRectRgn(0, 0, w + 1, h + 1, radius * 2, radius * 2);
    if (region) SetWindowRgn(g_hwnd, region, TRUE);  // system owns the region
}

static void StartAnimation(bool expand) {
    g_animTargetExpanded = expand;
    g_animFromW = g_currentW;
    g_animFromH = g_currentH;
    g_animStartMs = GetTickCount64();
    g_animating = true;
    SetTimer(g_hwnd, kTimerAnim, 16, nullptr);
}
static void Expand() {
    if (g_expanded && !g_animating) return;
    if (g_animating && g_animTargetExpanded) return;
    StartAnimation(true);  // also reverses a collapse already in flight
}
static void Collapse() {
    if (!g_expanded && !g_animating) return;
    if (g_animating && !g_animTargetExpanded) return;
    StartAnimation(false);  // also reverses an expand already in flight
}
static void AnimationTick() {
    const ULONGLONG now = GetTickCount64();
    double t = static_cast<double>(now - g_animStartMs) / kAnimDurationMs;
    if (t >= 1.0) t = 1.0;
    const double e = EaseOutBack(t);
    const int targetW = g_animTargetExpanded ? kExpandedW : kCollapsedW;
    const int targetH = g_animTargetExpanded ? kExpandedH : kCollapsedH;
    const int w = static_cast<int>(std::lround(g_animFromW + (targetW - g_animFromW) * e));
    const int h = static_cast<int>(std::lround(g_animFromH + (targetH - g_animFromH) * e));
    ResizeWindow(w, h);
    if (t >= 1.0) {
        KillTimer(g_hwnd, kTimerAnim);
        g_animating = false;
        g_expanded = g_animTargetExpanded;
        ResizeWindow(targetW, targetH);
        InvalidateRect(g_hwnd, nullptr, FALSE);
        // Mouse state may have changed mid-animation: re-evaluate it, so a
        // hover that arrived during a collapse re-expands, and a leave that
        // arrived during an expand still collapses after the delay.
        if (!g_expanded && g_hovering &&
            GetTickCount64() >= g_hoverSuppressUntilMs) {
            Expand();
        } else if (g_expanded && !g_hovering) {
            SetTimer(g_hwnd, kTimerCollapse, kCollapseDelayMs, nullptr);
        }
    }
}

// Button hit rects for the expanded layout (device pixels).
static void GetButtonRects(float clientW, float clientH, Gdiplus::RectF& prev,
                           Gdiplus::RectF& play, Gdiplus::RectF& next) {
    const float cy = clientH - ScaleF(10.0f) - ScaleF(11.0f);
    const float bw = ScaleF(34.0f);
    const float bh = ScaleF(22.0f);
    const float cx = clientW / 2.0f;
    const float spacing = ScaleF(45.0f);
    prev = Gdiplus::RectF(cx - spacing - bw / 2.0f, cy - bh / 2.0f, bw, bh);
    play = Gdiplus::RectF(cx - bw / 2.0f, cy - bh / 2.0f, bw, bh);
    next = Gdiplus::RectF(cx + spacing - bw / 2.0f, cy - bh / 2.0f, bw, bh);
}

// ---------------------------------------------------------------- drawing
static void DrawEqualizer(Gdiplus::Graphics& g, float x, float y, float maxH,
                          bool playing) {
    Gdiplus::SolidBrush white(Gdiplus::Color(255, 255, 255, 255));
    const float barW = ScaleF(2.0f);
    const float gap = ScaleF(2.0f);
    for (int i = 0; i < 5; ++i) {
        float h = maxH * 0.3f;
        if (playing) {
            const double phase = g_frame * 0.45 + i * 1.3;
            h = maxH * static_cast<float>(0.35 + 0.65 * (0.5 + 0.5 * std::sin(phase)));
        }
        g.FillRectangle(&white, x + i * (barW + gap), y + maxH - h, barW, h);
    }
}

static void DrawRing(Gdiplus::Graphics& g, const Gdiplus::RectF& rc, bool playing) {
    const Gdiplus::Color color = playing ? Gdiplus::Color(255, 48, 199, 89)   // #30C759
                                         : Gdiplus::Color(255, 110, 110, 110);
    Gdiplus::Pen pen(color, ScaleF(2.5f));
    pen.SetAlignment(Gdiplus::PenAlignmentCenter);
    g.DrawArc(&pen, rc, -90.0f, 360.0f);
}

static void DrawPrevIcon(Gdiplus::Graphics& g, Gdiplus::PointF c, float size) {
    Gdiplus::SolidBrush white(Gdiplus::Color(255, 255, 255, 255));
    const float half = size / 2.0f;
    g.FillRectangle(&white, c.X - half, c.Y - half, ScaleF(2.5f), size);
    Gdiplus::PointF pts[3] = {Gdiplus::PointF(c.X + half, c.Y - half),
                              Gdiplus::PointF(c.X + half, c.Y + half),
                              Gdiplus::PointF(c.X - half + ScaleF(4.0f), c.Y)};
    g.FillPolygon(&white, pts, 3);
}
static void DrawNextIcon(Gdiplus::Graphics& g, Gdiplus::PointF c, float size) {
    Gdiplus::SolidBrush white(Gdiplus::Color(255, 255, 255, 255));
    const float half = size / 2.0f;
    g.FillRectangle(&white, c.X + half - ScaleF(2.5f), c.Y - half, ScaleF(2.5f), size);
    Gdiplus::PointF pts[3] = {Gdiplus::PointF(c.X - half, c.Y - half),
                              Gdiplus::PointF(c.X - half, c.Y + half),
                              Gdiplus::PointF(c.X + half - ScaleF(4.0f), c.Y)};
    g.FillPolygon(&white, pts, 3);
}
static void DrawPlayPauseIcon(Gdiplus::Graphics& g, Gdiplus::PointF c, float size,
                              bool isPlaying) {
    Gdiplus::SolidBrush white(Gdiplus::Color(255, 255, 255, 255));
    const float half = size / 2.0f;
    if (isPlaying) {
        g.FillRectangle(&white, c.X - ScaleF(6.0f), c.Y - half, ScaleF(3.5f), size);
        g.FillRectangle(&white, c.X + ScaleF(2.5f), c.Y - half, ScaleF(3.5f), size);
    } else {
        Gdiplus::PointF pts[3] = {Gdiplus::PointF(c.X - half + ScaleF(2.0f), c.Y - half),
                                  Gdiplus::PointF(c.X - half + ScaleF(2.0f), c.Y + half),
                                  Gdiplus::PointF(c.X + half, c.Y)};
        g.FillPolygon(&white, pts, 3);
    }
}

static MediaState SnapshotMedia() {
    std::lock_guard<std::mutex> lock(g_mediaMutex);
    return g_media;
}
static double DisplayPosition(const MediaState& media) {
    double pos = media.positionSec;
    if (media.isPlaying && media.durationSec > 0.0) {
        const double elapsed =
            std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                          media.updatedAt)
                .count();
        pos += elapsed;
        if (pos > media.durationSec) pos = media.durationSec;
    }
    return pos;
}

static void PaintCollapsed(Gdiplus::Graphics& g, float w, float h,
                           const MediaState& media, const SYSTEMTIME& st) {
    Gdiplus::SolidBrush white(Gdiplus::Color(255, 255, 255, 255));
    Gdiplus::SolidBrush dim(Gdiplus::Color(128, 255, 255, 255));  // rgba .5
    auto fontTime = MakeFont(ScaleF(13.0f), true);
    auto fontText = MakeFont(ScaleF(11.0f), false);
    Gdiplus::StringFormat fmt;
    fmt.SetLineAlignment(Gdiplus::StringAlignmentCenter);
    fmt.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
    fmt.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);

    const std::wstring time = FormatClockHHMM(st);
    const float timeX = ScaleF(12.0f);
    g.DrawString(time.c_str(), -1, fontTime.get(), Gdiplus::RectF(timeX, 0.0f, w, h),
                 &fmt, &white);
    const float timeW = MeasureTextWidth(g, fontTime.get(), time);
    const float sepX = timeX + timeW + ScaleF(8.0f);
    const float eqW = media.isPlaying ? ScaleF(30.0f) : ScaleF(12.0f);
    const float textW = std::max(0.0f, w - sepX - eqW);
    std::wstring text;
    Gdiplus::Brush* brush = &white;
    if (media.hasSession && !media.title.empty()) {
        text = media.title;
        if (!media.artist.empty()) text += L"  \u2022  " + media.artist;
    } else {
        text = L"Tidak ada media diputar";
        brush = &dim;
    }
    g.DrawString(text.c_str(), -1, fontText.get(),
                 Gdiplus::RectF(sepX, 0.0f, textW, h), &fmt, brush);
    if (media.isPlaying) {
        const float maxH = ScaleF(14.0f);
        DrawEqualizer(g, w - ScaleF(26.0f), (h - maxH) / 2.0f, maxH, true);
    }
}

static void PaintExpanded(Gdiplus::Graphics& g, float w, float h,
                          const MediaState& media, const SYSTEMTIME& st) {
    Gdiplus::SolidBrush white(Gdiplus::Color(255, 255, 255, 255));
    Gdiplus::SolidBrush dim(Gdiplus::Color(128, 255, 255, 255));   // rgba .5
    Gdiplus::SolidBrush dimmer(Gdiplus::Color(102, 255, 255, 255));
    Gdiplus::SolidBrush track(Gdiplus::Color(56, 255, 255, 255));  // rgba .22
    auto fontDate = MakeFont(ScaleF(11.0f), false);
    auto fontTime = MakeFont(ScaleF(13.0f), true);
    auto fontTitle = MakeFont(ScaleF(15.0f), true);
    auto fontArtist = MakeFont(ScaleF(11.5f), false);
    auto fontSmall = MakeFont(ScaleF(10.0f), false);
    auto fontTiny = MakeFont(ScaleF(9.5f), false);

    // Header: green ring (left), date + bold time (center), equalizer (right).
    DrawRing(g, Gdiplus::RectF(ScaleF(14.0f), ScaleF(10.0f), ScaleF(20.0f), ScaleF(20.0f)),
             media.isPlaying);
    const std::wstring date = FormatDateShort(st);
    const std::wstring time = FormatClockHHMM(st);
    const float dateW = MeasureTextWidth(g, fontDate.get(), date);
    const float timeW = MeasureTextWidth(g, fontTime.get(), time);
    const float headerW = dateW + ScaleF(8.0f) + timeW;
    float hx = (w - headerW) / 2.0f;
    Gdiplus::StringFormat fmtLeft;
    fmtLeft.SetLineAlignment(Gdiplus::StringAlignmentCenter);
    fmtLeft.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
    g.DrawString(date.c_str(), -1, fontDate.get(),
                 Gdiplus::RectF(hx, ScaleF(8.0f), dateW, ScaleF(24.0f)), &fmtLeft, &dim);
    hx += dateW + ScaleF(8.0f);
    g.DrawString(time.c_str(), -1, fontTime.get(),
                 Gdiplus::RectF(hx, ScaleF(8.0f), timeW, ScaleF(24.0f)), &fmtLeft, &white);
    DrawEqualizer(g, w - ScaleF(36.0f), ScaleF(13.0f), ScaleF(14.0f), media.isPlaying);

    // Artwork 62x62, rounded ~8px, left below the header.
    const Gdiplus::RectF artRect(ScaleF(16.0f), ScaleF(36.0f), ScaleF(62.0f), ScaleF(62.0f));
    if (media.artwork) {
        Gdiplus::GraphicsPath clip;
        AddRoundedRectPath(clip, artRect, ScaleF(8.0f));
        g.SetClip(&clip);
        g.DrawImage(media.artwork.get(), artRect);
        g.ResetClip();
    } else {
        Gdiplus::SolidBrush placeholder(Gdiplus::Color(255, 38, 38, 38));
        FillRoundedRect(g, artRect, ScaleF(8.0f), placeholder);
    }

    // Title / artist+album / source app, right of the artwork.
    Gdiplus::StringFormat fmtEllipsis;
    fmtEllipsis.SetTrimming(Gdiplus::StringTrimmingEllipsisCharacter);
    fmtEllipsis.SetFormatFlags(Gdiplus::StringFormatFlagsNoWrap);
    const float textX = ScaleF(90.0f);
    const float textW = w - textX - ScaleF(16.0f);
    const std::wstring title =
        media.hasSession && !media.title.empty() ? media.title : L"Tidak ada media diputar";
    g.DrawString(title.c_str(), -1, fontTitle.get(),
                 Gdiplus::RectF(textX, ScaleF(38.0f), textW, ScaleF(22.0f)),
                 &fmtEllipsis, &white);
    std::wstring sub;
    if (media.hasSession) {
        sub = media.artist;
        if (!media.album.empty()) {
            if (!sub.empty()) sub += L"  \u2022  ";
            sub += media.album;
        }
        if (sub.empty()) sub = L"Artis tidak diketahui";
    }
    if (!sub.empty()) {
        g.DrawString(sub.c_str(), -1, fontArtist.get(),
                     Gdiplus::RectF(textX, ScaleF(60.0f), textW, ScaleF(18.0f)),
                     &fmtEllipsis, &dim);
    }
    if (media.hasSession && !media.sourceApp.empty()) {
        g.DrawString(media.sourceApp.c_str(), -1, fontSmall.get(),
                     Gdiplus::RectF(textX, ScaleF(78.0f), textW, ScaleF(16.0f)),
                     &fmtEllipsis, &dimmer);
    }

    // Progress bar (4px, white fill on rgba .22 track) + elapsed / remaining.
    const double pos = DisplayPosition(media);
    const double dur = media.durationSec;
    const Gdiplus::RectF barRect(ScaleF(16.0f), ScaleF(104.0f), w - ScaleF(32.0f),
                                 ScaleF(4.0f));
    FillRoundedRect(g, barRect, ScaleF(2.0f), track);
    if (dur > 0.0) {
        const double frac = std::max(0.0, std::min(1.0, pos / dur));
        if (frac > 0.0) {
            const Gdiplus::RectF fillRect(barRect.X, barRect.Y,
                                          static_cast<float>(barRect.Width * frac),
                                          barRect.Height);
            FillRoundedRect(g, fillRect, ScaleF(2.0f), white);
        }
    }
    const std::wstring elapsed = dur > 0.0 ? FormatDuration(pos, false) : L"00:00";
    const std::wstring remaining =
        dur > 0.0 ? FormatDuration(dur - pos, true) : L"-00:00";
    Gdiplus::StringFormat fmtRight;
    fmtRight.SetAlignment(Gdiplus::StringAlignmentFar);
    g.DrawString(elapsed.c_str(), -1, fontTiny.get(),
                 Gdiplus::RectF(barRect.X, ScaleF(110.0f), ScaleF(60.0f), ScaleF(12.0f)),
                 &fmtLeft, &dim);
    g.DrawString(remaining.c_str(), -1, fontTiny.get(),
                 Gdiplus::RectF(barRect.GetRight() - ScaleF(60.0f), ScaleF(110.0f),
                                ScaleF(60.0f), ScaleF(12.0f)),
                 &fmtRight, &dim);

    // Controls, centered at the bottom, ~45px apart, 17px white icons.
    // Dots pagination is intentionally omitted: with one panel only it adds
    // noise, and the bottom row is already used by the controls.
    GetButtonRects(w, h, g_btnPrev, g_btnPlay, g_btnNext);
    const float iconSize = ScaleF(17.0f);
    DrawPrevIcon(g, Gdiplus::PointF(g_btnPrev.X + g_btnPrev.Width / 2.0f,
                                    g_btnPrev.Y + g_btnPrev.Height / 2.0f),
                 iconSize);
    DrawPlayPauseIcon(g, Gdiplus::PointF(g_btnPlay.X + g_btnPlay.Width / 2.0f,
                                         g_btnPlay.Y + g_btnPlay.Height / 2.0f),
                      iconSize, media.isPlaying);
    DrawNextIcon(g, Gdiplus::PointF(g_btnNext.X + g_btnNext.Width / 2.0f,
                                    g_btnNext.Y + g_btnNext.Height / 2.0f),
                 iconSize);
}

static void OnPaint() {
    PAINTSTRUCT ps{};
    HDC hdc = BeginPaint(g_hwnd, &ps);
    RECT rc{};
    GetClientRect(g_hwnd, &rc);
    const int w = rc.right - rc.left;
    const int h = rc.bottom - rc.top;
    if (w > 0 && h > 0) {
        // Double buffer: draw to an offscreen bitmap, then blit once.
        Gdiplus::Bitmap buffer(w, h, PixelFormat32bppARGB);
        Gdiplus::Graphics g(&buffer);
        g.SetSmoothingMode(Gdiplus::SmoothingModeAntiAlias);
        g.SetTextRenderingHint(Gdiplus::TextRenderingHintClearTypeGridFit);
        Gdiplus::SolidBrush black(Gdiplus::Color(255, 0, 0, 0));
        FillRoundedRect(g, Gdiplus::RectF(0.0f, 0.0f, static_cast<float>(w),
                                          static_cast<float>(h)),
                        static_cast<float>(std::min(ScaleI(kExpandedRadius), h / 2)),
                        black);
        const MediaState media = SnapshotMedia();
        SYSTEMTIME st{};
        GetLocalTime(&st);
        if (g_expanded || g_animating) {
            PaintExpanded(g, static_cast<float>(w), static_cast<float>(h), media, st);
        } else {
            PaintCollapsed(g, static_cast<float>(w), static_cast<float>(h), media, st);
        }
        Gdiplus::Graphics screen(hdc);
        screen.DrawImage(&buffer, 0, 0);
    }
    EndPaint(g_hwnd, &ps);
}

// ---------------------------------------------------------------- window proc
static bool PointInRectF(const Gdiplus::RectF& rc, int x, int y) {
    return x >= rc.X && x <= rc.GetRight() && y >= rc.Y && y <= rc.GetBottom();
}

static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_CREATE:
            ResizeWindow(kCollapsedW, kCollapsedH);
            SetTimer(hwnd, kTimerUi, 100, nullptr);  // 10 fps: clock + equalizer
            return 0;

        case WM_PAINT:
            OnPaint();
            return 0;

        case WM_ERASEBKGND:
            return 1;  // fully painted in WM_PAINT; avoids flicker

        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;  // never steal focus from the active app

        case WM_MOUSEMOVE: {
            g_hovering = true;
            TRACKMOUSEEVENT tme{};
            tme.cbSize = sizeof(tme);
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = hwnd;
            TrackMouseEvent(&tme);
            KillTimer(hwnd, kTimerCollapse);
            const ULONGLONG now = GetTickCount64();
            if (!g_expanded && !g_animating && now >= g_hoverSuppressUntilMs) {
                Expand();
            }
            return 0;
        }
        case WM_MOUSELEAVE:
            g_hovering = false;
            if (g_expanded && !g_animating) {
                SetTimer(hwnd, kTimerCollapse, kCollapseDelayMs, nullptr);
            }
            return 0;

        case WM_LBUTTONDOWN: {
            const int x = GET_X_LPARAM(lParam);
            const int y = GET_Y_LPARAM(lParam);
            if (g_expanded && !g_animating) {
                RECT rc{};
                GetClientRect(hwnd, &rc);
                GetButtonRects(static_cast<float>(rc.right),
                               static_cast<float>(rc.bottom), g_btnPrev, g_btnPlay,
                               g_btnNext);
                if (PointInRectF(g_btnPlay, x, y)) {
                    SendMediaCommandAsync(MediaCommand::Toggle);
                    return 0;
                }
                if (PointInRectF(g_btnPrev, x, y)) {
                    SendMediaCommandAsync(MediaCommand::Previous);
                    return 0;
                }
                if (PointInRectF(g_btnNext, x, y)) {
                    SendMediaCommandAsync(MediaCommand::Next);
                    return 0;
                }
                Collapse();
                g_hoverSuppressUntilMs = GetTickCount64() + 600;
                return 0;
            }
            if (!g_expanded && !g_animating) Expand();
            return 0;
        }

        case WM_TIMER:
            if (wParam == kTimerUi) {
                ++g_frame;
                InvalidateRect(hwnd, nullptr, FALSE);
            } else if (wParam == kTimerAnim) {
                AnimationTick();
            } else if (wParam == kTimerCollapse) {
                KillTimer(hwnd, kTimerCollapse);
                if (g_expanded && !g_hovering) Collapse();
            }
            return 0;

        case WM_DPICHANGED:
            ResizeWindow(g_currentW, g_currentH);
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;

        case kTrayMsg:
            if (lParam == WM_RBUTTONUP) {
                ShowTrayMenu();
            } else if (lParam == WM_LBUTTONDBLCLK) {
                if (g_expanded) Collapse(); else Expand();
            }
            return 0;

        case kMediaUpdatedMsg:
            InvalidateRect(hwnd, nullptr, FALSE);
            return 0;

        case WM_DESTROY:
            KillTimer(hwnd, kTimerUi);
            KillTimer(hwnd, kTimerAnim);
            KillTimer(hwnd, kTimerCollapse);
            RemoveTrayIcon();
            g_stopWorker.store(true);
            if (g_workerThread.joinable()) g_workerThread.join();
            PostQuitMessage(0);
            return 0;

        default:
            return DefWindowProcW(hwnd, msg, wParam, lParam);
    }
}

int WINAPI wWinMain(HINSTANCE hInstance, HINSTANCE /*hPrevInstance*/,
                    PWSTR /*pCmdLine*/, int /*nCmdShow*/) {
    // Per-monitor DPI awareness, best effort on older Windows 10 builds.
    if (!SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2)) {
        SetProcessDPIAware();
    }

    Gdiplus::GdiplusStartupInput gdiplusInput;
    if (Gdiplus::GdiplusStartup(&g_gdiplusToken, &gdiplusInput, nullptr) !=
        Gdiplus::Ok) {
        return 1;
    }
    try {
        winrt::init_apartment(winrt::apartment_type::single_threaded);
    } catch (...) {
        // UI does not call WinRT directly; continue without it.
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInstance;
    wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = static_cast<HBRUSH>(GetStockObject(BLACK_BRUSH));
    wc.lpszClassName = kWindowClass;
    if (!RegisterClassExW(&wc)) {
        Gdiplus::GdiplusShutdown(g_gdiplusToken);
        return 1;
    }

    g_hwnd = CreateWindowExW(
        WS_EX_TOPMOST | WS_EX_TOOLWINDOW, kWindowClass, kAppName, WS_POPUP,
        0, 0, kCollapsedW, kCollapsedH, nullptr, nullptr, hInstance, nullptr);
    if (!g_hwnd) {
        Gdiplus::GdiplusShutdown(g_gdiplusToken);
        return 1;
    }
    ShowWindow(g_hwnd, SW_SHOWNOACTIVATE);
    UpdateWindow(g_hwnd);
    AddTrayIcon();

    g_workerThread = std::thread(MediaWorkerMain);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    g_stopWorker.store(true);
    if (g_workerThread.joinable()) g_workerThread.join();
    Gdiplus::GdiplusShutdown(g_gdiplusToken);
    return static_cast<int>(msg.wParam);
}
