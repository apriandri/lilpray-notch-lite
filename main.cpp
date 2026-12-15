// Lilpray Notch Lite v3 - native C++ (Win32 + Direct2D + DirectWrite + WIC
// + C++/WinRT), no external libraries.
// Only two features: clock + Now Playing.
//
// v3 styling ("like a real notch", approved from preview): the notch is
// flush with the top edge of the screen (y = 0, no gap, not a floating
// card), with concave (inverted) top corner fillets like a MacBook notch /
// Dynamic Island and large rounded bottom corners. Collapsed is a slim
// 308x38 pill (mini artwork, clock, track, green equalizer); expanded is
// 430x182 (ring + date/time + equalizer header, 64px artwork, progress,
// white circular play/pause button). Dragging the notch slides it
// horizontally along the top edge (position remembered in the registry,
// so it can be moved off the Chrome tab strip); double-click shrinks it
// to a slim line at the top edge, hover brings the pill back. The expanded
// progress bar is seekable when the player reports position support:
// click jumps, drag scrubs with a preview, release sends
// TryChangePlaybackPositionAsync from a background thread.
// The shape
// is one ID2D1PathGeometry
// used for fill, content clip, shadow and hit-testing, so the concave
// fillets are click-through exactly where they are transparent.
//
// Rendering (v2): WS_EX_LAYERED window, Direct2D into a 32bpp premultiplied
// DIB, UpdateLayeredWindow per-pixel alpha; DirectWrite text (grayscale AA);
// artwork decoded with WIC on the UI thread from raw SMTC thumbnail bytes.
//
// Build: cl.exe /nologo /EHsc /std:c++17 /O2 /MT /DUNICODE /D_UNICODE main.cpp
//   /link /SUBSYSTEM:WINDOWS windowsapp.lib user32.lib gdi32.lib shell32.lib
//   ole32.lib advapi32.lib   (d2d1/dwrite/windowscodecs via #pragma below, so
//   the existing GitHub Actions workflow needs no change)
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
#include <d2d1.h>
#include <d2d1helper.h>
#include <dwrite.h>
#include <wincodec.h>
#include <wrl/client.h>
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
#pragma comment(lib, "d2d1.lib")
#pragma comment(lib, "dwrite.lib")
#pragma comment(lib, "windowscodecs.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "gdi32.lib")
#pragma comment(lib, "shell32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "advapi32.lib")

using Microsoft::WRL::ComPtr;

namespace smtc = winrt::Windows::Media::Control;
namespace streams = winrt::Windows::Storage::Streams;

// ---------------------------------------------------------------- constants
constexpr wchar_t kWindowClass[] = L"LilprayNotchLite";
constexpr wchar_t kAppName[] = L"LilprayNotchLite";
constexpr wchar_t kRunKey[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Run";
// Own settings key (separate from the Run startup entry above): the dragged
// horizontal position lives here and nowhere else.
constexpr wchar_t kSettingsKey[] = L"Software\\LilprayNotchLite";
constexpr wchar_t kCenterOffsetValue[] = L"CenterOffsetPermyriad";

constexpr float kCollapsedW = 308.0f;  // logical px, slim pill (v3 preview)
constexpr float kCollapsedH = 38.0f;
constexpr float kExpandedW = 430.0f;
constexpr float kExpandedH = 182.0f;
constexpr float kCollapsedBottomRadius = 22.0f;  // rounded bottom corners
constexpr float kExpandedBottomRadius = 36.0f;
constexpr float kCollapsedFillet = 14.0f;  // concave top corner fillets
constexpr float kExpandedFillet = 16.0f;
// Slim line (double-click): same width as the pill, ~7px tall, small
// bottom radius and fillet so the outline stays valid at that height.
constexpr float kSlimW = kCollapsedW;
constexpr float kSlimH = 7.0f;
constexpr float kSlimBottomRadius = 3.0f;
constexpr float kSlimFillet = 4.0f;  // fillet + bottom radius <= kSlimH
constexpr int kDragThresholdPx = 5;  // device px before a press becomes a drag
constexpr float kEdgeMargin = 4.0f;  // logical px kept from the screen edges
// Transparent window padding: room for the concave fillets + shadow on the
// sides and below. Top padding is ZERO: the notch is flush with the top
// edge of the screen, so nothing may be drawn (or shadowed) above y = 0.
constexpr float kPadX = 30.0f;
constexpr float kPadBottom = 20.0f;
constexpr int kAnimDurationMs = 300;  // spring-like, ~250-350 ms
constexpr int kCollapseDelayMs = 1500;

constexpr UINT kTimerUi = 1;        // equalizer/progress (16 ms) or clock (500 ms)
constexpr UINT kTimerAnim = 2;      // expand/collapse interpolation
constexpr UINT kTimerCollapse = 3;  // one-shot, mouse-leave delay

constexpr UINT kTrayMsg = WM_USER + 1;
constexpr UINT kMediaUpdatedMsg = WM_USER + 2;
constexpr int kTrayIconId = 1;
constexpr int kMenuStartup = 1001;
constexpr int kMenuExit = 1002;
constexpr int kMenuCenter = 1003;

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
    bool canSeek = false;  // Controls().IsPlaybackPositionEnabled()
    std::chrono::steady_clock::time_point updatedAt =
        std::chrono::steady_clock::now();
    // Raw encoded thumbnail (JPEG/PNG) fetched by the worker; decoded with
    // WIC on the UI thread so no D2D resource is touched off-thread.
    std::shared_ptr<const std::vector<uint8_t>> artworkBytes;
    std::wstring artworkKey;  // title + artist + album, for cache invalidation
};

struct FRect {
    float x = 0, y = 0, w = 0, h = 0;
    float Right() const { return x + w; }
    float Bottom() const { return y + h; }
    float CenterX() const { return x + w / 2.0f; }
    float CenterY() const { return y + h / 2.0f; }
    bool Contains(float px, float py) const {
        return px >= x && px <= Right() && py >= y && py <= Bottom();
    }
    D2D1_RECT_F ToD2D() const { return D2D1::RectF(x, y, Right(), Bottom()); }
};

static HWND g_hwnd = nullptr;
// Settled mode: expanded, collapsed pill, or slim line (g_slim implies
// !g_expanded). While animating, g_animTarget* describe where it lands.
static bool g_expanded = false;
static bool g_slim = false;
static bool g_hovering = false;
static bool g_animating = false;
static bool g_animTargetExpanded = false;
static bool g_animTargetSlim = false;
// Dragged position: notch center as a fraction of the primary screen width
// away from screen center (-0.5..0.5), so it survives resolution/DPI
// changes. Persisted to HKCU\Software\LilprayNotchLite on drag end.
static double g_centerOffsetFraction = 0.0;
// Press/drag tracking. A press on non-button area only becomes a click on
// release (and only if it never crossed the drag threshold), so dragging
// never triggers expand/collapse and releasing after a drag never clicks.
static bool g_pressPending = false;   // left button down, click not yet fired
static bool g_dragging = false;
static bool g_ignoreNextUp = false;   // release after a double-click
static POINT g_pressScreenPt{};
static int g_pressCenterDevX = 0;     // notch center (device px) at press
static ULONGLONG g_slimHoverArmAtMs = 0;  // hover restores slim only after this
static bool g_suppressExpandUntilLeave = false;  // after slim -> pill restore
static float g_currentW = kCollapsedW;  // logical notch size (float: smooth anim)
static float g_currentH = kCollapsedH;
static float g_animFromW = kCollapsedW;
static float g_animFromH = kCollapsedH;
static ULONGLONG g_animStartMs = 0;
static ULONGLONG g_hoverSuppressUntilMs = 0;  // after click-collapse, ignore hover
static int g_hoverButton = -1;  // 0=prev, 1=play/pause, 2=next, -1=none
// Seek / scrubbing (expanded progress bar). While scrubbing, the preview
// position wins over SMTC polling; after release, the seeked position is
// held until polling confirms it (or ~2 s), so the bar never jumps back.
static bool g_scrubbing = false;
static bool g_hoverSeek = false;
static double g_scrubPosSec = 0.0;
static std::wstring g_scrubKey;  // track the scrub started on
static bool g_seekHoldActive = false;
static double g_seekHoldPosSec = 0.0;
static std::wstring g_seekHoldKey;
static std::chrono::steady_clock::time_point g_seekHoldAt{};
static int g_lastRenderedMinute = -1;
static bool g_uiTimerFast = false;

// Defined in the window/animation section below; the tray menu needs them.
static void ResizeWindow(float logicalW, float logicalH);
static void RestoreFromSlim();

static std::mutex g_mediaMutex;
static MediaState g_media;
static std::atomic<bool> g_stopWorker{false};
static std::thread g_workerThread;

// ---------------------------------------------------------------- D2D resources
// Device-independent: factories + text formats. Device-dependent: DC render
// target, brush, layers, artwork bitmap (recreated on D2DERR_RECREATE_TARGET).
static ComPtr<ID2D1Factory> g_d2dFactory;
static ComPtr<IDWriteFactory> g_dwriteFactory;
static ComPtr<IWICImagingFactory> g_wicFactory;
static ComPtr<ID2D1DCRenderTarget> g_rt;
static ComPtr<ID2D1SolidColorBrush> g_brush;
static ComPtr<ID2D1Layer> g_contentLayer;
static ComPtr<ID2D1Layer> g_artworkLayer;
static ComPtr<ID2D1Bitmap> g_artworkBitmap;
static std::wstring g_artworkBitmapKey;  // key g_artworkBitmap was built from

struct TextFormats {
    ComPtr<IDWriteTextFormat> headerDate;   // 11.5 regular
    ComPtr<IDWriteTextFormat> headerTime;   // 13 semibold
    ComPtr<IDWriteTextFormat> title;        // 15 semibold
    ComPtr<IDWriteTextFormat> artist;       // 11.5 regular
    ComPtr<IDWriteTextFormat> caption;  // not 'small': windows.h rpcndr macro        // 10.5 regular
    ComPtr<IDWriteTextFormat> tinyLeft;     // 10 regular, left
    ComPtr<IDWriteTextFormat> tinyRight;    // 10 regular, right
    ComPtr<IDWriteTextFormat> collapsedTime;  // 13 semibold
    ComPtr<IDWriteTextFormat> collapsedText;  // 11.5 regular
};
static TextFormats g_formats;

// Offscreen DIB the DC render target binds to (premultiplied ARGB).
static HDC g_memDc = nullptr;
static HBITMAP g_dib = nullptr;
static HBITMAP g_dibOld = nullptr;
static int g_dibW = 0;
static int g_dibH = 0;

// ---------------------------------------------------------------- helpers
static float DpiScale() {
    if (g_hwnd == nullptr) return 1.0f;
    const UINT dpi = GetDpiForWindow(g_hwnd);
    return dpi != 0 ? static_cast<float>(dpi) / 96.0f : 1.0f;
}

static std::wstring FormatClockHHMM(const SYSTEMTIME& st) {
    wchar_t buf[16];
    swprintf_s(buf, L"%02d:%02d", st.wHour, st.wMinute);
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

// Spring-like ease-out-back, approximating cubic-bezier(.34,1.32,.5,1).
static double EaseOutBack(double t) {
    const double c1 = 1.70158;
    const double c3 = c1 + 1.0;
    const double u = t - 1.0;
    return 1.0 + c3 * u * u * u + c1 * u * u;
}
static float Clamp01(float v) { return std::max(0.0f, std::min(1.0f, v)); }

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

// Fetch the raw encoded thumbnail bytes; decoding happens on the UI thread.
static std::shared_ptr<const std::vector<uint8_t>> FetchArtworkBytes(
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
        auto bytes = std::make_shared<std::vector<uint8_t>>(
            static_cast<size_t>(size));
        reader.ReadBytes(winrt::array_view<uint8_t>(*bytes));
        return bytes;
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

static void PollMediaOnce(
    smtc::GlobalSystemMediaTransportControlsSessionManager& manager,
    std::wstring& lastArtworkKey,
    std::shared_ptr<const std::vector<uint8_t>>& lastArtworkBytes) {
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
            lastArtworkBytes.reset();
            PublishMedia(next);
            return;
        }
        auto props = session.TryGetMediaPropertiesAsync().get();
        if (!props) {
            lastArtworkKey.clear();
            lastArtworkBytes.reset();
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
            try {
                auto controls = playback.Controls();
                next.canSeek =
                    controls && controls.IsPlaybackPositionEnabled();
            } catch (...) {
                next.canSeek = false;  // player does not report seek support
            }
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
            lastArtworkBytes = FetchArtworkBytes(props);
        }
        next.artworkBytes = lastArtworkBytes;
        PublishMedia(next);
    } catch (const winrt::hresult_error&) {
        // Transient SMTC failure: report an empty state, retry next poll.
        lastArtworkKey.clear();
        lastArtworkBytes.reset();
        PublishMedia(MediaState{});
    } catch (...) {
        lastArtworkKey.clear();
        lastArtworkBytes.reset();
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
    std::shared_ptr<const std::vector<uint8_t>> lastArtworkBytes;
    while (!g_stopWorker.load()) {
        PollMediaOnce(manager, lastArtworkKey, lastArtworkBytes);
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

// Seek to an absolute position (seconds). Same pattern as the transport
// commands: fresh session lookup on a background thread, never .get() on
// the UI thread. Players that do not support seeking simply ignore it.
static void SendSeekAsync(double positionSec) {
    if (positionSec < 0.0) positionSec = 0.0;
    std::thread([positionSec]() {
        try {
            winrt::init_apartment(winrt::apartment_type::multi_threaded);
            auto manager =
                smtc::GlobalSystemMediaTransportControlsSessionManager::RequestAsync().get();
            if (!manager) return;
            auto session = manager.GetCurrentSession();
            if (!session) return;
            const auto ticks =
                static_cast<int64_t>(positionSec * 10000000.0);  // 100 ns units
            // C++/WinRT projection takes raw 100ns ticks (int64_t) here,
            // not a TimeSpan (MSVC C2664 otherwise).
            session.TryChangePlaybackPositionAsync(ticks).get();
        } catch (...) {
            // A seek the current app rejects is silently ignored.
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

// Dragged position persistence: center offset stored as per-myriad
// (1/10000) of the screen width in a signed REG_DWORD under our own key.
// The Run startup entry is never touched here.
static void LoadCenterOffset() {
    g_centerOffsetFraction = 0.0;
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kSettingsKey, 0, KEY_READ, &key) !=
        ERROR_SUCCESS) {
        return;
    }
    DWORD raw = 0;
    DWORD size = sizeof(raw);
    DWORD type = 0;
    const LONG rc = RegQueryValueExW(key, kCenterOffsetValue, nullptr, &type,
                                     reinterpret_cast<BYTE*>(&raw), &size);
    RegCloseKey(key);
    if (rc != ERROR_SUCCESS || type != REG_DWORD || size != sizeof(raw)) return;
    const int permyriad = static_cast<int>(static_cast<int32_t>(raw));
    const double fraction = static_cast<double>(permyriad) / 10000.0;
    g_centerOffsetFraction = std::max(-0.5, std::min(0.5, fraction));
}

static void SaveCenterOffset() {
    HKEY key = nullptr;
    if (RegCreateKeyExW(HKEY_CURRENT_USER, kSettingsKey, 0, nullptr, 0,
                        KEY_SET_VALUE, nullptr, &key, nullptr) != ERROR_SUCCESS) {
        return;
    }
    const int permyriad = static_cast<int>(
        std::lround(g_centerOffsetFraction * 10000.0));
    const DWORD raw =
        static_cast<DWORD>(static_cast<int32_t>(permyriad));
    RegSetValueExW(key, kCenterOffsetValue, 0, REG_DWORD,
                   reinterpret_cast<const BYTE*>(&raw), sizeof(raw));
    RegCloseKey(key);
}

static void ClearSavedCenterOffset() {
    HKEY key = nullptr;
    if (RegOpenKeyExW(HKEY_CURRENT_USER, kSettingsKey, 0, KEY_SET_VALUE,
                      &key) != ERROR_SUCCESS) {
        return;
    }
    RegDeleteValueW(key, kCenterOffsetValue);
    RegCloseKey(key);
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
    AppendMenuW(menu, MF_STRING, kMenuCenter, L"Posisi tengah");
    AppendMenuW(menu, MF_SEPARATOR, 0, nullptr);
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
    } else if (cmd == kMenuCenter) {
        // Escape hatch if the notch was dragged somewhere awkward (or is
        // a slim line the user cannot find): back to screen center, saved
        // position cleared, slim line restored to the pill.
        g_centerOffsetFraction = 0.0;
        ClearSavedCenterOffset();
        ResizeWindow(g_currentW, g_currentH);
        if (g_slim || (g_animating && g_animTargetSlim)) RestoreFromSlim();
    } else if (cmd == kMenuExit) {
        DestroyWindow(g_hwnd);
    }
}

// ---------------------------------------------------------------- D2D setup
static bool CreateTextFormat(const wchar_t* family, float size,
                             DWRITE_FONT_WEIGHT weight,
                             DWRITE_TEXT_ALIGNMENT alignment,
                             ComPtr<IDWriteTextFormat>& out) {
    if (FAILED(g_dwriteFactory->CreateTextFormat(
            family, nullptr, weight, DWRITE_FONT_STYLE_NORMAL,
            DWRITE_FONT_STRETCH_NORMAL, size, L"en-us", &out))) {
        return false;
    }
    out->SetTextAlignment(alignment);
    out->SetParagraphAlignment(DWRITE_PARAGRAPH_ALIGNMENT_CENTER);
    out->SetWordWrapping(DWRITE_WORD_WRAPPING_NO_WRAP);
    return true;
}

static bool EnsureFactories() {
    if (!g_d2dFactory) {
        if (FAILED(D2D1CreateFactory(D2D1_FACTORY_TYPE_SINGLE_THREADED,
                                     g_d2dFactory.GetAddressOf()))) {
            return false;
        }
    }
    if (!g_dwriteFactory) {
        if (FAILED(DWriteCreateFactory(
                DWRITE_FACTORY_TYPE_SHARED, __uuidof(IDWriteFactory),
                reinterpret_cast<IUnknown**>(g_dwriteFactory.GetAddressOf())))) {
            return false;
        }
    }
    if (!g_wicFactory) {
        // Best effort: without WIC the artwork placeholder is drawn instead.
        CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER,
                         IID_PPV_ARGS(&g_wicFactory));
    }
    if (!g_formats.title) {
        // "Segoe UI Variable Text" first (Nusa font stack), "Segoe UI" fallback.
        // DirectWrite does not error on a missing family, so check explicitly.
        const wchar_t* family = L"Segoe UI";
        ComPtr<IDWriteFontCollection> collection;
        if (SUCCEEDED(g_dwriteFactory->GetSystemFontCollection(&collection, FALSE)) &&
            collection) {
            UINT32 index = 0;
            BOOL exists = FALSE;
            if (SUCCEEDED(collection->FindFamilyName(L"Segoe UI Variable Text",
                                                     &index, &exists)) &&
                exists) {
                family = L"Segoe UI Variable Text";
            }
        }
        const DWRITE_FONT_WEIGHT kSemi = DWRITE_FONT_WEIGHT_SEMI_BOLD;
        const DWRITE_FONT_WEIGHT kReg = DWRITE_FONT_WEIGHT_NORMAL;
        const DWRITE_TEXT_ALIGNMENT kLeft = DWRITE_TEXT_ALIGNMENT_LEADING;
        const DWRITE_TEXT_ALIGNMENT kRight = DWRITE_TEXT_ALIGNMENT_TRAILING;
        CreateTextFormat(family, 12.5f, kReg, kLeft, g_formats.headerDate);
        CreateTextFormat(family, 14.0f, kSemi, kLeft, g_formats.headerTime);
        CreateTextFormat(family, 16.0f, kSemi, kLeft, g_formats.title);
        CreateTextFormat(family, 12.5f, kReg, kLeft, g_formats.artist);
        CreateTextFormat(family, 11.0f, kReg, kLeft, g_formats.caption);
        CreateTextFormat(family, 11.0f, kReg, kLeft, g_formats.tinyLeft);
        CreateTextFormat(family, 11.0f, kReg, kRight, g_formats.tinyRight);
        CreateTextFormat(family, 13.0f, kSemi, kLeft, g_formats.collapsedTime);
        CreateTextFormat(family, 12.0f, kReg, kLeft, g_formats.collapsedText);
    }
    return g_d2dFactory && g_dwriteFactory && g_formats.title;
}

static void DiscardDeviceResources() {
    g_artworkBitmap.Reset();
    g_artworkBitmapKey.clear();
    g_artworkLayer.Reset();
    g_contentLayer.Reset();
    g_brush.Reset();
    g_rt.Reset();
}

static bool EnsureDeviceResources() {
    if (!EnsureFactories()) return false;
    if (!g_rt) {
        const D2D1_RENDER_TARGET_PROPERTIES props = D2D1::RenderTargetProperties(
            D2D1_RENDER_TARGET_TYPE_DEFAULT,
            D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
                              D2D1_ALPHA_MODE_PREMULTIPLIED),
            96.0f, 96.0f, D2D1_RENDER_TARGET_USAGE_NONE,
            D2D1_FEATURE_LEVEL_DEFAULT);
        if (FAILED(g_d2dFactory->CreateDCRenderTarget(&props, &g_rt))) {
            return false;
        }
        // Grayscale AA: ClearType assumes an opaque background and would
        // fringe against the transparent layered surface.
        g_rt->SetTextAntialiasMode(D2D1_TEXT_ANTIALIAS_MODE_GRAYSCALE);
        g_rt->SetAntialiasMode(D2D1_ANTIALIAS_MODE_PER_PRIMITIVE);
    }
    if (!g_brush &&
        FAILED(g_rt->CreateSolidColorBrush(D2D1::ColorF(1, 1, 1, 1), &g_brush))) {
        return false;
    }
    if (!g_contentLayer && FAILED(g_rt->CreateLayer(nullptr, &g_contentLayer))) {
        return false;
    }
    if (!g_artworkLayer && FAILED(g_rt->CreateLayer(nullptr, &g_artworkLayer))) {
        return false;
    }
    return true;
}

// Grow-only DIB: allocated once at the largest size seen (expanded + shadow
// at the current DPI), reused every frame; UpdateLayeredWindow presents only
// the current window rectangle from its top-left corner.
static bool EnsureDib(int w, int h) {
    if (g_dib && g_dibW >= w && g_dibH >= h) return true;
    if (!g_memDc) {
        g_memDc = CreateCompatibleDC(nullptr);
        if (!g_memDc) return false;
    }
    BITMAPINFO bmi{};
    bmi.bmiHeader.biSize = sizeof(BITMAPINFOHEADER);
    bmi.bmiHeader.biWidth = w;
    bmi.bmiHeader.biHeight = -h;  // top-down
    bmi.bmiHeader.biPlanes = 1;
    bmi.bmiHeader.biBitCount = 32;
    bmi.bmiHeader.biCompression = BI_RGB;
    void* bits = nullptr;
    HBITMAP dib = CreateDIBSection(nullptr, &bmi, DIB_RGB_COLORS, &bits,
                                   nullptr, 0);
    if (!dib) return false;
    HBITMAP old = static_cast<HBITMAP>(SelectObject(g_memDc, dib));
    if (g_dib) {
        DeleteObject(g_dib);
    } else {
        g_dibOld = old;  // stock bitmap, restored at shutdown
    }
    g_dib = dib;
    g_dibW = w;
    g_dibH = h;
    return true;
}

static void ReleaseDib() {
    if (g_memDc) {
        if (g_dibOld) SelectObject(g_memDc, g_dibOld);
        if (g_dib) DeleteObject(g_dib);
        DeleteDC(g_memDc);
    }
    g_memDc = nullptr;
    g_dib = nullptr;
    g_dibOld = nullptr;
    g_dibW = 0;
    g_dibH = 0;
}

// ---------------------------------------------------------------- draw helpers
// All drawing is in logical px; Render() sets a DPI scale transform, and
// every layout function receives the notch origin (ox, oy) which already
// includes the shadow padding.
static void SetBrush(float r, float g, float b, float a) {
    g_brush->SetColor(D2D1::ColorF(r, g, b, a));
}
static void SetBrushWhite(float a) { SetBrush(1.0f, 1.0f, 1.0f, a); }

static void FillRounded(const FRect& rc, float radius) {
    const float r = std::max(0.0f, std::min(radius, std::min(rc.w, rc.h) / 2.0f));
    const D2D1_ROUNDED_RECT rr = D2D1::RoundedRect(rc.ToD2D(), r, r);
    g_rt->FillRoundedRectangle(&rr, g_brush.Get());
}
static void FillTriangle(float x1, float y1, float x2, float y2, float x3,
                         float y3) {
    ComPtr<ID2D1PathGeometry> geometry;
    if (FAILED(g_d2dFactory->CreatePathGeometry(&geometry))) return;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(geometry->Open(&sink))) return;
    sink->BeginFigure(D2D1::Point2F(x1, y1), D2D1_FIGURE_BEGIN_FILLED);
    sink->AddLine(D2D1::Point2F(x2, y2));
    sink->AddLine(D2D1::Point2F(x3, y3));
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    if (FAILED(sink->Close())) return;
    g_rt->FillGeometry(geometry.Get(), g_brush.Get());
}

// Draw one line of text in rc (vertically centered by the format), with
// character ellipsis when it overflows. Brush color is set by the caller.
static void DrawTextLine(const std::wstring& text, IDWriteTextFormat* format,
                         const FRect& rc) {
    if (!format || text.empty() || rc.w <= 0.0f) return;
    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(g_dwriteFactory->CreateTextLayout(
            text.c_str(), static_cast<UINT32>(text.size()), format, rc.w, rc.h,
            &layout))) {
        return;
    }
    ComPtr<IDWriteInlineObject> ellipsis;
    if (SUCCEEDED(g_dwriteFactory->CreateEllipsisTrimmingSign(format, &ellipsis))) {
        DWRITE_TRIMMING trimming{};
        trimming.granularity = DWRITE_TRIMMING_GRANULARITY_CHARACTER;
        layout->SetTrimming(&trimming, ellipsis.Get());
    }
    g_rt->DrawTextLayout(D2D1::Point2F(rc.x, rc.y), layout.Get(), g_brush.Get(),
                         D2D1_DRAW_TEXT_OPTIONS_CLIP);
}

static float MeasureText(const std::wstring& text, IDWriteTextFormat* format) {
    if (!format || text.empty()) return 0.0f;
    ComPtr<IDWriteTextLayout> layout;
    if (FAILED(g_dwriteFactory->CreateTextLayout(
            text.c_str(), static_cast<UINT32>(text.size()), format, 10000.0f,
            100.0f, &layout))) {
        return 0.0f;
    }
    DWRITE_TEXT_METRICS metrics{};
    if (FAILED(layout->GetMetrics(&metrics))) return 0.0f;
    return metrics.widthIncludingTrailingWhitespace;
}

// Decode the cached thumbnail bytes into a D2D bitmap (UI thread only).
// Rebuilt only when the track key changes or after device loss (which clears
// g_artworkBitmapKey). A failed decode keeps the placeholder and is not
// retried until the key changes.
static void EnsureArtworkBitmap(const MediaState& media) {
    if (media.artworkKey == g_artworkBitmapKey) return;
    g_artworkBitmapKey = media.artworkKey;
    g_artworkBitmap.Reset();
    if (!media.artworkBytes || media.artworkBytes->empty() || !g_wicFactory ||
        !g_rt) {
        return;
    }
    ComPtr<IWICStream> stream;
    if (FAILED(g_wicFactory->CreateStream(&stream))) return;
    if (FAILED(stream->InitializeFromMemory(
            const_cast<BYTE*>(media.artworkBytes->data()),
            static_cast<DWORD>(media.artworkBytes->size())))) {
        return;
    }
    ComPtr<IWICBitmapDecoder> decoder;
    if (FAILED(g_wicFactory->CreateDecoderFromStream(
            stream.Get(), nullptr, WICDecodeMetadataCacheOnDemand, &decoder))) {
        return;
    }
    ComPtr<IWICBitmapFrameDecode> frame;
    if (FAILED(decoder->GetFrame(0, &frame))) return;
    ComPtr<IWICFormatConverter> converter;
    if (FAILED(g_wicFactory->CreateFormatConverter(&converter))) return;
    if (FAILED(converter->Initialize(frame.Get(), GUID_WICPixelFormat32bppPBGRA,
                                     WICBitmapDitherTypeNone, nullptr, 0.0,
                                     WICBitmapPaletteTypeMedianCut))) {
        return;
    }
    const D2D1_BITMAP_PROPERTIES props = D2D1::BitmapProperties(
        D2D1::PixelFormat(DXGI_FORMAT_B8G8R8A8_UNORM,
                          D2D1_ALPHA_MODE_PREMULTIPLIED),
        96.0f, 96.0f);
    g_rt->CreateBitmapFromWicBitmap(converter.Get(), &props, &g_artworkBitmap);
}

// ---------------------------------------------------------------- layout
// Button hit rects in notch-local logical px (expanded layout). Drawing and
// hit-testing both use this, so they can never drift apart. Play/pause is
// the 42px white circle; its hit rect is a little larger (48px).
static void GetButtonRects(FRect& prev, FRect& play, FRect& next) {
    const float cy = 150.0f;
    const float cx = kExpandedW / 2.0f;
    const float spacing = 64.0f;
    prev = FRect{cx - spacing - 22.0f, cy - 22.0f, 44.0f, 44.0f};
    play = FRect{cx - 24.0f, cy - 24.0f, 48.0f, 48.0f};
    next = FRect{cx + spacing - 22.0f, cy - 22.0f, 44.0f, 44.0f};
}

// Progress bar geometry (expanded layout, notch-local logical px). The
// hit rect is taller than the 5px bar, extended mostly upward: artwork
// ends at y=106 and the play button hit rect starts at y=126, so
// 111..126 is free. Drawing and hit-testing share these rects.
static FRect ProgressBarRect() {
    return FRect{22.0f, 120.0f, kExpandedW - 44.0f, 5.0f};
}
static FRect ProgressHitRect() {
    const FRect bar = ProgressBarRect();
    return FRect{bar.x, 111.0f, bar.w, 15.0f};
}
static bool SeekAvailable(const MediaState& media) {
    return media.hasSession && media.canSeek && media.durationSec > 0.0;
}
// Notch-local x -> seek position in seconds, clamped to 0..duration.
static double SeekPositionAt(float lx, const MediaState& media) {
    const FRect bar = ProgressBarRect();
    double frac = (static_cast<double>(lx) - bar.x) / bar.w;
    if (frac < 0.0) frac = 0.0;
    if (frac > 1.0) frac = 1.0;
    return frac * media.durationSec;
}

static MediaState SnapshotMedia() {
    std::lock_guard<std::mutex> lock(g_mediaMutex);
    return g_media;
}
static double DisplayPosition(const MediaState& media) {
    if (g_scrubbing) {
        // Scrub preview: polling must not overwrite it mid-drag.
        double preview = g_scrubPosSec;
        if (preview < 0.0) preview = 0.0;
        if (media.durationSec > 0.0 && preview > media.durationSec)
            preview = media.durationSec;
        return preview;
    }
    if (g_seekHoldActive && media.artworkKey == g_seekHoldKey) {
        const double heldFor =
            std::chrono::duration<double>(std::chrono::steady_clock::now() -
                                          g_seekHoldAt)
                .count();
        if (heldFor < 2.0) {
            double held = g_seekHoldPosSec;
            if (media.isPlaying) held += heldFor;
            if (held < 0.0) held = 0.0;
            if (media.durationSec > 0.0 && held > media.durationSec)
                held = media.durationSec;
            return held;
        }
    }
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

// ---------------------------------------------------------------- drawing
static void DrawEqualizer(float x, float y, float maxH, bool playing) {
    if (playing) {
        SetBrush(0x30 / 255.0f, 0xC7 / 255.0f, 0x59 / 255.0f, 1.0f);  // #30C759
    } else {
        SetBrushWhite(0.35f);  // dim grey when paused / no media
    }
    const float barW = 3.0f;
    const float gap = 2.5f;
    const double tSec = static_cast<double>(GetTickCount64()) / 1000.0;
    for (int i = 0; i < 5; ++i) {
        float h = maxH * 0.30f;
        if (playing) {
            const double phase = tSec * 4.5 + i * 1.3;
            h = maxH * static_cast<float>(0.35 + 0.65 * (0.5 + 0.5 * std::sin(phase)));
        }
        FillRounded(FRect{x + i * (barW + gap), y + maxH - h, barW, h}, barW / 2.0f);
    }
}
// Total equalizer width: 5 bars of 3px + 4 gaps of 2.5px.
constexpr float kEqualizerW = 25.0f;

static void DrawRing(float cx, float cy, bool playing) {
    if (playing) {
        SetBrush(0x30 / 255.0f, 0xC7 / 255.0f, 0x59 / 255.0f, 1.0f);  // #30C759
    } else {
        SetBrushWhite(0.35f);
    }
    const D2D1_ELLIPSE ring = D2D1::Ellipse(D2D1::Point2F(cx, cy), 11.0f, 11.0f);
    g_rt->DrawEllipse(&ring, g_brush.Get(), 2.0f);
    const D2D1_ELLIPSE dot = D2D1::Ellipse(D2D1::Point2F(cx, cy), 3.0f, 3.0f);
    g_rt->FillEllipse(&dot, g_brush.Get());
}

static void DrawPrevIcon(float cx, float cy, float size, float alpha) {
    SetBrushWhite(alpha);
    const float half = size / 2.0f;
    FillRounded(FRect{cx - half, cy - half, 3.0f, size}, 1.0f);
    FillTriangle(cx + half, cy - half, cx + half, cy + half, cx - half + 5.0f, cy);
}
static void DrawNextIcon(float cx, float cy, float size, float alpha) {
    SetBrushWhite(alpha);
    const float half = size / 2.0f;
    FillRounded(FRect{cx + half - 3.0f, cy - half, 3.0f, size}, 1.0f);
    FillTriangle(cx - half, cy - half, cx - half, cy + half, cx + half - 5.0f, cy);
}
// Play/pause glyph. dark=true draws it black (inside the white circle).
static void DrawPlayPauseIcon(float cx, float cy, float size, bool isPlaying,
                              bool dark, float alpha) {
    if (dark) {
        SetBrush(0.0f, 0.0f, 0.0f, alpha);
    } else {
        SetBrushWhite(alpha);
    }
    const float half = size / 2.0f;
    if (isPlaying) {
        FillRounded(FRect{cx - 7.0f, cy - half, 4.5f, size}, 1.5f);
        FillRounded(FRect{cx + 2.5f, cy - half, 4.5f, size}, 1.5f);
    } else {
        FillTriangle(cx - half + 3.0f, cy - half, cx - half + 3.0f, cy + half,
                     cx + half, cy);
    }
}

// Artwork (or placeholder) cover-cropped into a rounded rect. Shared by the
// 64px expanded artwork and the 22px collapsed mini artwork.
static void DrawArtwork(const FRect& art, float radius) {
    if (g_artworkBitmap) {
        ComPtr<ID2D1RoundedRectangleGeometry> clip;
        if (SUCCEEDED(g_d2dFactory->CreateRoundedRectangleGeometry(
                D2D1::RoundedRect(art.ToD2D(), radius, radius), &clip))) {
            g_rt->PushLayer(
                D2D1::LayerParameters(art.ToD2D(), clip.Get()),
                g_artworkLayer.Get());
            const D2D1_SIZE_U px = g_artworkBitmap->GetPixelSize();
            const float srcW = static_cast<float>(px.width);
            const float srcH = static_cast<float>(px.height);
            float cropW = srcW, cropH = srcH, cropX = 0.0f, cropY = 0.0f;
            if (srcW > 0.0f && srcH > 0.0f) {
                const float side = std::min(srcW, srcH);
                cropW = cropH = side;
                cropX = (srcW - side) / 2.0f;
                cropY = (srcH - side) / 2.0f;
            }
            const D2D1_RECT_F src = D2D1::RectF(cropX, cropY, cropX + cropW,
                                                cropY + cropH);
            g_rt->DrawBitmap(g_artworkBitmap.Get(), art.ToD2D(), 1.0f,
                             D2D1_BITMAP_INTERPOLATION_MODE_LINEAR, &src);
            g_rt->PopLayer();
            return;
        }
    }
    // Placeholder: dark grey tile + dim music note, scaled to the tile.
    SetBrush(38.0f / 255.0f, 38.0f / 255.0f, 38.0f / 255.0f, 1.0f);
    FillRounded(art, radius);
    const float k = art.w / 64.0f;
    SetBrushWhite(0.35f);
    FillRounded(FRect{art.CenterX() + 5.0f * k, art.CenterY() - 13.0f * k,
                      std::max(1.5f, 2.5f * k), 20.0f * k},
                1.0f);
    const D2D1_ELLIPSE head = D2D1::Ellipse(
        D2D1::Point2F(art.CenterX() + 1.0f * k, art.CenterY() + 8.0f * k),
        6.5f * k, 5.0f * k);
    g_rt->FillEllipse(&head, g_brush.Get());
}

// ox,oy = notch origin. Fixed 308x38 collapsed pill: mini artwork, clock,
// track (ellipsis), green equalizer. Drawn top-anchored during animation.
static void PaintCollapsed(float ox, float oy, const MediaState& media,
                           const SYSTEMTIME& st) {
    DrawArtwork(FRect{ox + 14.0f, oy + 8.0f, 22.0f, 22.0f}, 6.0f);

    const std::wstring time = FormatClockHHMM(st);
    const float timeX = ox + 44.0f;
    SetBrushWhite(1.0f);
    DrawTextLine(time, g_formats.collapsedTime.Get(),
                 FRect{timeX, oy, 60.0f, kCollapsedH});
    const float timeW = MeasureText(time, g_formats.collapsedTime.Get());
    const float textX = timeX + timeW + 10.0f;
    const float eqX = ox + kCollapsedW - 16.0f - kEqualizerW;
    const float textW = std::max(0.0f, eqX - 8.0f - textX);
    if (media.hasSession && !media.title.empty()) {
        std::wstring text = media.title;
        if (!media.artist.empty()) text += L"  \u2014  " + media.artist;
        SetBrushWhite(0.75f);
        DrawTextLine(text, g_formats.collapsedText.Get(),
                     FRect{textX, oy, textW, kCollapsedH});
    } else {
        SetBrushWhite(0.5f);
        DrawTextLine(L"Tidak ada media diputar", g_formats.collapsedText.Get(),
                     FRect{textX, oy, textW, kCollapsedH});
    }
    DrawEqualizer(eqX, oy + 12.0f, 14.0f, media.isPlaying);
}

// Fixed 430x182 expanded design, drawn at origin ox,oy and clipped to the
// current notch shape by the caller during animation.
static void PaintExpanded(float ox, float oy, const MediaState& media,
                          const SYSTEMTIME& st) {
    // Header: ring (left), date + bold time (center), equalizer (right).
    DrawRing(ox + 35.0f, oy + 22.0f, media.isPlaying);
    const std::wstring date = FormatDateShort(st);
    const std::wstring time = FormatClockHHMM(st);
    const float dateW = MeasureText(date, g_formats.headerDate.Get());
    const float timeW = MeasureText(time, g_formats.headerTime.Get());
    const float headerW = dateW + 8.0f + timeW;
    float hx = ox + (kExpandedW - headerW) / 2.0f;
    SetBrushWhite(0.55f);
    DrawTextLine(date, g_formats.headerDate.Get(), FRect{hx, oy + 10.0f, dateW + 2.0f, 24.0f});
    hx += dateW + 8.0f;
    SetBrushWhite(1.0f);
    DrawTextLine(time, g_formats.headerTime.Get(), FRect{hx, oy + 10.0f, timeW + 2.0f, 24.0f});
    DrawEqualizer(ox + kExpandedW - 22.0f - kEqualizerW, oy + 14.0f, 16.0f,
                  media.isPlaying);

    // Artwork 64x64, radius 14, left below the header.
    DrawArtwork(FRect{ox + 22.0f, oy + 42.0f, 64.0f, 64.0f}, 14.0f);

    // Title / artist+album / source app, right of the artwork.
    const float textX = ox + 102.0f;
    const float textW = kExpandedW - 102.0f - 22.0f;
    const std::wstring title =
        media.hasSession && !media.title.empty() ? media.title
                                                 : L"Tidak ada media diputar";
    SetBrushWhite(1.0f);
    DrawTextLine(title, g_formats.title.Get(),
                 FRect{textX, oy + 44.0f, textW, 24.0f});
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
        SetBrushWhite(0.55f);
        DrawTextLine(sub, g_formats.artist.Get(),
                     FRect{textX, oy + 68.0f, textW, 18.0f});
    }
    if (media.hasSession && !media.sourceApp.empty()) {
        SetBrushWhite(0.38f);
        DrawTextLine(media.sourceApp, g_formats.caption.Get(),
                     FRect{textX, oy + 86.0f, textW, 16.0f});
    }

    // Progress bar (5px, white fill on rgba .18 track). Interactive when
    // the player supports seeking: click jumps, drag scrubs with preview.
    const double pos = DisplayPosition(media);
    const double dur = media.durationSec;
    FRect bar = ProgressBarRect();
    bar.x += ox;
    bar.y += oy;
    SetBrushWhite(0.18f);
    FillRounded(bar, 2.5f);
    float fillW = 0.0f;
    if (dur > 0.0) {
        const double frac = std::max(0.0, std::min(1.0, pos / dur));
        fillW = static_cast<float>(bar.w * frac);
        if (frac > 0.0) {
            SetBrushWhite(1.0f);
            FillRounded(FRect{bar.x, bar.y, std::max(bar.h, fillW), bar.h},
                        2.5f);
        }
    }
    if (SeekAvailable(media) && (g_hoverSeek || g_scrubbing) &&
        !g_animating) {
        // Knob at the fill end: signals the bar can be dragged.
        const float knobR = g_scrubbing ? 7.0f : 6.0f;
        const float knobX =
            std::max(bar.x, std::min(bar.Right(), bar.x + fillW));
        SetBrushWhite(1.0f);
        const D2D1_ELLIPSE knob = D2D1::Ellipse(
            D2D1::Point2F(knobX, bar.CenterY()), knobR, knobR);
        g_rt->FillEllipse(&knob, g_brush.Get());
    }

    // Bottom row: elapsed (left), controls (center), remaining (right).
    const std::wstring elapsed = dur > 0.0 ? FormatDuration(pos, false) : L"00:00";
    const std::wstring remaining =
        dur > 0.0 ? FormatDuration(dur - pos, true) : L"-00:00";
    SetBrushWhite(g_scrubbing ? 1.0f : 0.55f);
    DrawTextLine(elapsed, g_formats.tinyLeft.Get(),
                 FRect{ox + 22.0f, oy + 138.0f, 60.0f, 24.0f});
    DrawTextLine(remaining, g_formats.tinyRight.Get(),
                 FRect{ox + kExpandedW - 82.0f, oy + 138.0f, 60.0f, 24.0f});

    // Controls. Without a session they stay visible but dimmed (as in the
    // v2 screenshot); clicks are still sent and simply do nothing.
    const float ctrlAlpha = media.hasSession ? 1.0f : 0.35f;
    FRect prev, play, next;
    GetButtonRects(prev, play, next);
    const FRect buttons[3] = {prev, play, next};
    for (int i = 0; i < 3; ++i) {
        if (i == 1) continue;  // play hover grows its circle instead
        if (g_hoverButton == i && !g_animating) {
            SetBrushWhite(0.10f);
            const D2D1_ELLIPSE hl = D2D1::Ellipse(
                D2D1::Point2F(ox + buttons[i].CenterX(),
                               oy + buttons[i].CenterY()),
                20.0f, 20.0f);
            g_rt->FillEllipse(&hl, g_brush.Get());
        }
    }
    DrawPrevIcon(ox + prev.CenterX(), oy + prev.CenterY(), 20.0f,
                 0.92f * ctrlAlpha);
    DrawNextIcon(ox + next.CenterX(), oy + next.CenterY(), 20.0f,
                 0.92f * ctrlAlpha);
    // Play/pause: white circle (42px, grows slightly on hover), black glyph.
    const bool playHover = g_hoverButton == 1 && !g_animating;
    const float playR = playHover ? 22.5f : 21.0f;
    SetBrushWhite(ctrlAlpha);
    const D2D1_ELLIPSE circle = D2D1::Ellipse(
        D2D1::Point2F(ox + play.CenterX(), oy + play.CenterY()), playR, playR);
    g_rt->FillEllipse(&circle, g_brush.Get());
    DrawPlayPauseIcon(ox + play.CenterX(), oy + play.CenterY(), 18.0f,
                      media.isPlaying, true, ctrlAlpha);
}

// ---------------------------------------------------------------- notch shape
// How far the current size is from collapsed (0) to expanded (1); drives
// the bottom radius and fillet interpolation during the morph animation.
static float ExpandFraction() {
    return Clamp01((g_currentH - kCollapsedH) / (kExpandedH - kCollapsedH));
}
// 0 at the slim line, 1 at (and above) the collapsed pill height.
static float SlimFraction() {
    return Clamp01((g_currentH - kSlimH) / (kCollapsedH - kSlimH));
}
static float CurrentBottomRadius() {
    if (g_currentH < kCollapsedH) {
        const float f = SlimFraction();
        return kSlimBottomRadius + (kCollapsedBottomRadius - kSlimBottomRadius) * f;
    }
    const float f = ExpandFraction();
    return kCollapsedBottomRadius +
           (kExpandedBottomRadius - kCollapsedBottomRadius) * f;
}
static float CurrentFillet() {
    if (g_currentH < kCollapsedH) {
        const float f = SlimFraction();
        return kSlimFillet + (kCollapsedFillet - kSlimFillet) * f;
    }
    const float f = ExpandFraction();
    return kCollapsedFillet + (kExpandedFillet - kCollapsedFillet) * f;
}

// The notch outline as one path: flat top edge extending a fillet-width
// past each side, concave (inverted) quarter-circle fillets down to the
// vertical sides, large rounded bottom corners. `notch` is the main body
// (its top is y = 0, flush with the screen edge); the fillets reach
// fillet px beyond notch.x / notch.Right() at the top only.
static bool CreateNotchGeometry(const FRect& notch, float bottomRadius,
                                float fillet,
                                ComPtr<ID2D1PathGeometry>& out) {
    if (FAILED(g_d2dFactory->CreatePathGeometry(&out))) return false;
    ComPtr<ID2D1GeometrySink> sink;
    if (FAILED(out->Open(&sink))) return false;
    const float x = notch.x;
    const float y = notch.y;
    const float r = notch.Right();
    const float b = notch.Bottom();
    const float br = std::max(0.0f, std::min(bottomRadius, notch.h));
    const D2D1_SIZE_F filletSize = D2D1::SizeF(fillet, fillet);
    const D2D1_SIZE_F cornerSize = D2D1::SizeF(br, br);
    // Start at the outer end of the left fillet, walk clockwise.
    sink->BeginFigure(D2D1::Point2F(x - fillet, y), D2D1_FIGURE_BEGIN_FILLED);
    sink->AddLine(D2D1::Point2F(r + fillet, y));  // flat top, screen edge
    // Right concave fillet: center (r + fillet, y + fillet), top -> left
    // point through the top-left quadrant (counter-clockwise on screen).
    sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(r, y + fillet), filletSize, 0.0f,
                                  D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE,
                                  D2D1_ARC_SIZE_SMALL));
    sink->AddLine(D2D1::Point2F(r, b - br));  // right side
    sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(r - br, b), cornerSize, 0.0f,
                                  D2D1_SWEEP_DIRECTION_CLOCKWISE,
                                  D2D1_ARC_SIZE_SMALL));
    sink->AddLine(D2D1::Point2F(x + br, b));  // bottom
    sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(x, b - br), cornerSize, 0.0f,
                                  D2D1_SWEEP_DIRECTION_CLOCKWISE,
                                  D2D1_ARC_SIZE_SMALL));
    sink->AddLine(D2D1::Point2F(x, y + fillet));  // left side
    // Left concave fillet: center (x - fillet, y + fillet), right -> top
    // point through the top-right quadrant (counter-clockwise on screen).
    sink->AddArc(D2D1::ArcSegment(D2D1::Point2F(x - fillet, y), filletSize, 0.0f,
                                  D2D1_SWEEP_DIRECTION_COUNTER_CLOCKWISE,
                                  D2D1_ARC_SIZE_SMALL));
    sink->EndFigure(D2D1_FIGURE_END_CLOSED);
    return SUCCEEDED(sink->Close());
}

// Soft shadow: stacked translucent copies of the notch shape, grown to the
// sides and downward only (top stays at y = 0, so no shadow ever appears
// above the screen edge). Largest layer reaches ~10px past the body and
// ~26px past the fillet tip: inside kPadX (30) / kPadBottom (20), so it
// fades out before the window edge instead of clipping.
static void DrawShadow(const FRect& notch, float bottomRadius, float fillet) {
    for (int i = 12; i >= 1; --i) {
        const float grow = static_cast<float>(i) * 0.85f;
        const FRect rc{notch.x - grow, notch.y, notch.w + grow * 2.0f,
                       notch.h + grow};
        ComPtr<ID2D1PathGeometry> shape;
        if (!CreateNotchGeometry(rc, bottomRadius + grow, fillet, shape)) {
            continue;
        }
        SetBrush(0.0f, 0.0f, 0.0f, 0.022f);
        g_rt->FillGeometry(shape.Get(), g_brush.Get());
    }
}

// Render one frame and present it with UpdateLayeredWindow.
static void Render() {
    if (g_hwnd == nullptr) return;
    const float dpi = DpiScale();
    const int notchDevW = static_cast<int>(std::lround(g_currentW * dpi));
    const int notchDevH = static_cast<int>(std::lround(g_currentH * dpi));
    const int padXDev = static_cast<int>(std::lround(kPadX * dpi));
    const int padBottomDev = static_cast<int>(std::lround(kPadBottom * dpi));
    const int winW = notchDevW + padXDev * 2;
    const int winH = notchDevH + padBottomDev;  // no top padding: flush top
    if (winW <= 0 || winH <= 0) return;
    if (!EnsureDeviceResources() || !EnsureDib(winW, winH)) return;

    const MediaState media = SnapshotMedia();
    EnsureArtworkBitmap(media);
    SYSTEMTIME st{};
    GetLocalTime(&st);
    g_lastRenderedMinute = st.wMinute;

    RECT bindRect{0, 0, winW, winH};
    if (FAILED(g_rt->BindDC(g_memDc, &bindRect))) {
        DiscardDeviceResources();
        return;
    }
    g_rt->BeginDraw();
    g_rt->Clear(D2D1::ColorF(0.0f, 0.0f, 0.0f, 0.0f));
    g_rt->SetTransform(D2D1::Matrix3x2F::Scale(dpi, dpi));

    // Notch body: x offset by the side padding, y = 0 flush with the top
    // edge of the screen. The shape's top edge is drawn exactly at y = 0
    // (the window itself starts at screen y = 0), so there is no gap.
    const FRect notch{kPadX, 0.0f, g_currentW, g_currentH};
    const float bottomRadius = CurrentBottomRadius();
    const float fillet = CurrentFillet();
    DrawShadow(notch, bottomRadius, fillet);
    ComPtr<ID2D1PathGeometry> shape;
    const bool haveShape =
        CreateNotchGeometry(notch, bottomRadius, fillet, shape);
    if (haveShape) {
        SetBrush(0.0f, 0.0f, 0.0f, 1.0f);  // black #000000
        g_rt->FillGeometry(shape.Get(), g_brush.Get());
        SetBrushWhite(0.07f);  // hairline edge so the notch reads on dark walls
        g_rt->DrawGeometry(shape.Get(), g_brush.Get(), 1.0f);
    }

    // Content cross-fade + clip to the current notch shape while animating.
    // Both layouts are anchored top-center at their fixed sizes, so the
    // expanded content is revealed by the growing notch (morph from the
    // pill) instead of being squashed.
    const float fraction = ExpandFraction();
    const D2D1_RECT_F shapeBounds = D2D1::RectF(
        notch.x - fillet, 0.0f, notch.Right() + fillet, notch.Bottom());
    if (fraction > 0.02f) {
        const float alpha = Clamp01((fraction - 0.15f) / 0.85f);
        if (haveShape) {
            g_rt->PushLayer(D2D1::LayerParameters(
                                shapeBounds, shape.Get(),
                                D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                D2D1::Matrix3x2F::Identity(), alpha),
                            g_contentLayer.Get());
        }
        PaintExpanded(kPadX + (g_currentW - kExpandedW) / 2.0f, 0.0f, media,
                      st);
        if (haveShape) g_rt->PopLayer();
    }
    if (fraction < 0.98f) {
        // Also fade with height below the pill, so no clipped slice of the
        // collapsed content shows inside the slim line.
        const float alpha = Clamp01(1.0f - fraction / 0.45f) *
                            Clamp01((g_currentH - kSlimH) / 16.0f);
        if (alpha > 0.0f) {
            if (haveShape) {
                g_rt->PushLayer(D2D1::LayerParameters(
                                    shapeBounds, shape.Get(),
                                    D2D1_ANTIALIAS_MODE_PER_PRIMITIVE,
                                    D2D1::Matrix3x2F::Identity(), alpha),
                                g_contentLayer.Get());
            }
            PaintCollapsed(kPadX + (g_currentW - kCollapsedW) / 2.0f, 0.0f,
                           media, st);
            if (haveShape) g_rt->PopLayer();
        }
    }

    const HRESULT hr = g_rt->EndDraw();
    if (hr == D2DERR_RECREATE_TARGET) {
        DiscardDeviceResources();
        return;  // next timer/media tick recreates and redraws
    }
    if (FAILED(hr)) return;

    RECT windowRect{};
    GetWindowRect(g_hwnd, &windowRect);
    POINT dst{windowRect.left, windowRect.top};
    SIZE size{winW, winH};
    POINT src{0, 0};
    BLENDFUNCTION blend{};
    blend.BlendOp = AC_SRC_OVER;
    blend.SourceConstantAlpha = 255;
    blend.AlphaFormat = AC_SRC_ALPHA;
    UpdateLayeredWindow(g_hwnd, nullptr, &dst, &size, g_memDc, &src, 0, &blend,
                        ULW_ALPHA);
}

// ---------------------------------------------------------------- window / animation
// The window is wider than the notch by kPadX on each side (room for the
// concave fillets + shadow) and taller by kPadBottom below. There is no
// top padding: the window's top edge is the screen's top edge (y = 0), so
// the notch sits flush like a real notch. WM_NCHITTEST makes everything
// outside the notch shape click-through.
// Window x for a notch of the given device width: the notch center sits at
// screen center + the dragged offset, clamped so the whole body including
// its concave fillets stays on the primary monitor with a small margin.
// Clamping is per current width, so expanding near an edge nudges the
// notch inward and collapsing lets it return; the saved offset is kept.
static int ClampCenterDevX(int centerDevX, int notchDevW) {
    const float dpi = DpiScale();
    const int fillet = static_cast<int>(std::lround(CurrentFillet() * dpi));
    const int margin = static_cast<int>(std::lround(kEdgeMargin * dpi));
    const int screenW = GetSystemMetrics(SM_CXSCREEN);  // primary monitor
    const int halfBody = notchDevW / 2 + fillet + margin;
    return std::max(halfBody, std::min(screenW - halfBody, centerDevX));
}

static int WindowXForNotchWidth(int notchDevW) {
    const float dpi = DpiScale();
    const int padX = static_cast<int>(std::lround(kPadX * dpi));
    const int screenW = GetSystemMetrics(SM_CXSCREEN);  // primary monitor
    const int desiredCenter = static_cast<int>(std::lround(
        screenW / 2.0 + g_centerOffsetFraction * screenW));
    const int center = ClampCenterDevX(desiredCenter, notchDevW);
    return center - notchDevW / 2 - padX;
}

static void ResizeWindow(float logicalW, float logicalH) {
    if (g_hwnd == nullptr) return;
    g_currentW = logicalW;
    g_currentH = logicalH;
    const float dpi = DpiScale();
    const int notchW = static_cast<int>(std::lround(logicalW * dpi));
    const int notchH = static_cast<int>(std::lround(logicalH * dpi));
    const int padX = static_cast<int>(std::lround(kPadX * dpi));
    const int padBottom = static_cast<int>(std::lround(kPadBottom * dpi));
    const int x = WindowXForNotchWidth(notchW);
    SetWindowPos(g_hwnd, HWND_TOPMOST, x, 0, notchW + padX * 2,
                 notchH + padBottom, SWP_NOACTIVATE);
    Render();
}

// 60 fps only while something actually moves (playing equalizer/progress);
// otherwise a slow 500 ms tick that just watches for the minute to change.
static void UpdateUiTimer() {
    if (g_hwnd == nullptr) return;
    const MediaState media = SnapshotMedia();
    const bool fast = media.isPlaying;
    if (fast == g_uiTimerFast) return;
    g_uiTimerFast = fast;
    SetTimer(g_hwnd, kTimerUi, fast ? 16 : 500, nullptr);
}

static void StartAnimation(bool expand, bool slim) {
    g_animTargetExpanded = expand;
    g_animTargetSlim = slim;
    g_animFromW = g_currentW;
    g_animFromH = g_currentH;
    g_animStartMs = GetTickCount64();
    g_animating = true;
    SetTimer(g_hwnd, kTimerAnim, 16, nullptr);
}
static void Expand() {
    if (g_expanded && !g_animating) return;
    if (g_animating && g_animTargetExpanded) return;
    StartAnimation(true, false);  // also reverses a collapse/slim in flight
}
static void Collapse() {
    if (!g_expanded && !g_slim && !g_animating) return;
    if (g_animating && !g_animTargetExpanded && !g_animTargetSlim) return;
    StartAnimation(false, false);  // also reverses an expand/slim in flight
}
static void ShrinkToSlim() {
    if (g_slim && !g_animating) return;
    if (g_animating && g_animTargetSlim) return;
    KillTimer(g_hwnd, kTimerCollapse);
    StartAnimation(false, true);
}
// Slim line -> pill. Hover-expand stays suppressed until the mouse leaves
// once, so restoring does not instantly balloon into the expanded panel
// while the cursor is still sitting on the notch.
static void RestoreFromSlim() {
    if (!g_slim && !(g_animating && g_animTargetSlim)) return;
    g_suppressExpandUntilLeave = true;
    StartAnimation(false, false);
}
static void AnimationTick() {
    const ULONGLONG now = GetTickCount64();
    double t = static_cast<double>(now - g_animStartMs) / kAnimDurationMs;
    if (t >= 1.0) t = 1.0;
    const double e = EaseOutBack(t);
    const float targetW = g_animTargetExpanded ? kExpandedW
                          : g_animTargetSlim   ? kSlimW
                                               : kCollapsedW;
    const float targetH = g_animTargetExpanded ? kExpandedH
                          : g_animTargetSlim   ? kSlimH
                                               : kCollapsedH;
    const float w = g_animFromW + (targetW - g_animFromW) * static_cast<float>(e);
    const float h = g_animFromH + (targetH - g_animFromH) * static_cast<float>(e);
    if (t >= 1.0) {
        KillTimer(g_hwnd, kTimerAnim);
        g_animating = false;
        g_expanded = g_animTargetExpanded;
        g_slim = g_animTargetSlim;
        if (g_slim) {
            // Grace period: the cursor is still where the double-click
            // happened; hover must not restore the pill immediately.
            g_slimHoverArmAtMs = GetTickCount64() + 700;
        }
        ResizeWindow(targetW, targetH);
        // Mouse state may have changed mid-animation: re-evaluate it, so a
        // hover that arrived during a collapse re-expands, and a leave that
        // arrived during an expand still collapses after the delay. Never
        // while pressing/dragging, in slim mode, or right after a slim
        // restore (that waits for the mouse to leave and come back).
        if (!g_expanded && !g_slim && g_hovering && !g_pressPending &&
            !g_dragging && !g_scrubbing && !g_suppressExpandUntilLeave &&
            GetTickCount64() >= g_hoverSuppressUntilMs) {
            Expand();
        } else if (g_expanded && !g_hovering && !g_dragging &&
                   !g_scrubbing) {
            SetTimer(g_hwnd, kTimerCollapse, kCollapseDelayMs, nullptr);
        }
    } else {
        ResizeWindow(w, h);
    }
}

// Client device px -> notch-local logical px. The notch body starts at
// (kPadX, 0) in the window; the concave fillets live at lx in
// [-fillet, 0) and (g_currentW, g_currentW + fillet] for ly < fillet.
static void ClientToNotch(int x, int y, float& lx, float& ly) {
    const float dpi = DpiScale();
    lx = static_cast<float>(x) / dpi - kPadX;
    ly = static_cast<float>(y) / dpi;
}
// Exact match for the drawn shape: main body with rounded bottom corners,
// plus the two concave fillet wedges at the top (the area inside the
// fillet's transparent quarter-disc is outside the notch).
static bool PointInNotch(float lx, float ly) {
    if (ly < 0.0f || ly > g_currentH) return false;
    const float fillet = CurrentFillet();
    if (lx < 0.0f) {
        if (lx < -fillet || ly > fillet) return false;
        const float dx = lx + fillet;   // center (-fillet, fillet)
        const float dy = ly - fillet;
        return dx * dx + dy * dy >= fillet * fillet;
    }
    if (lx > g_currentW) {
        if (lx > g_currentW + fillet || ly > fillet) return false;
        const float dx = lx - (g_currentW + fillet);  // center (W+fillet, fillet)
        const float dy = ly - fillet;
        return dx * dx + dy * dy >= fillet * fillet;
    }
    const float br = CurrentBottomRadius();
    if (ly > g_currentH - br) {
        float cx = -1.0f;
        if (lx < br) cx = br;
        if (lx > g_currentW - br) cx = g_currentW - br;
        if (cx >= 0.0f) {
            const float dx = lx - cx;
            const float dy = ly - (g_currentH - br);
            return dx * dx + dy * dy <= br * br;
        }
    }
    return true;
}
static int ButtonAt(float lx, float ly) {
    FRect prev, play, next;
    GetButtonRects(prev, play, next);
    if (prev.Contains(lx, ly)) return 0;
    if (play.Contains(lx, ly)) return 1;
    if (next.Contains(lx, ly)) return 2;
    return -1;
}

// ---------------------------------------------------------------- dragging
// Horizontal only, flush with the top edge throughout. The window surface
// does not change while dragging, so this just moves it (no re-render);
// the saved offset is updated in memory and written to the registry once,
// when the drag ends.
static int CurrentCenterDevX() {
    RECT rc{};
    GetWindowRect(g_hwnd, &rc);
    const float dpi = DpiScale();
    const int padX = static_cast<int>(std::lround(kPadX * dpi));
    const int notchW = static_cast<int>(std::lround(g_currentW * dpi));
    return rc.left + padX + notchW / 2;
}

static void DragMoveTo(int screenX) {
    const float dpi = DpiScale();
    const int padX = static_cast<int>(std::lround(kPadX * dpi));
    const int notchW = static_cast<int>(std::lround(g_currentW * dpi));
    const int screenW = GetSystemMetrics(SM_CXSCREEN);
    const int desired = g_pressCenterDevX + (screenX - g_pressScreenPt.x);
    const int center = ClampCenterDevX(desired, notchW);
    g_centerOffsetFraction =
        (static_cast<double>(center) - screenW / 2.0) / screenW;
    RECT rc{};
    GetWindowRect(g_hwnd, &rc);
    SetWindowPos(g_hwnd, HWND_TOPMOST, center - notchW / 2 - padX, 0,
                 rc.right - rc.left, rc.bottom - rc.top, SWP_NOACTIVATE);
}

static void EndDrag() {
    g_dragging = false;
    SaveCenterOffset();  // written once, on release
    if (!g_expanded) {
        // Do not balloon open just because the cursor ends the drag
        // hovering over the pill/line it just placed.
        g_hoverSuppressUntilMs = GetTickCount64() + 600;
        if (g_slim) g_slimHoverArmAtMs = GetTickCount64() + 700;
    }
}

// ---------------------------------------------------------------- window proc
static LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_CREATE:
            g_hwnd = hwnd;  // CreateWindowEx has not returned yet
            LoadCenterOffset();  // remembered drag position, clamped on use
            ResizeWindow(kCollapsedW, kCollapsedH);
            g_uiTimerFast = false;
            SetTimer(hwnd, kTimerUi, 500, nullptr);
            return 0;

        case WM_PAINT: {
            PAINTSTRUCT ps{};
            BeginPaint(hwnd, &ps);
            Render();
            EndPaint(hwnd, &ps);
            return 0;
        }
        case WM_ERASEBKGND:
            return 1;  // layered surface is fully presented in Render()

        case WM_NCHITTEST: {
            POINT pt{GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam)};
            ScreenToClient(hwnd, &pt);
            float lx = 0.0f, ly = 0.0f;
            ClientToNotch(pt.x, pt.y, lx, ly);
            // Transparent shadow padding (and rounded corners) click through.
            return PointInNotch(lx, ly) ? HTCLIENT : HTTRANSPARENT;
        }

        case WM_MOUSEACTIVATE:
            return MA_NOACTIVATE;  // never steal focus from the active app

        case WM_SETCURSOR: {
            // Horizontal-resize cursor over draggable notch area hints that
            // it can be slid along the top edge; buttons keep the arrow.
            if (LOWORD(lParam) == HTCLIENT) {
                POINT pt{};
                GetCursorPos(&pt);
                ScreenToClient(hwnd, &pt);
                float lx = 0.0f, ly = 0.0f;
                ClientToNotch(pt.x, pt.y, lx, ly);
                const bool overButton =
                    g_expanded && !g_animating && ButtonAt(lx, ly) >= 0;
                const bool overSeek =
                    g_expanded && !g_animating && !overButton &&
                    ProgressHitRect().Contains(lx, ly) &&
                    SeekAvailable(SnapshotMedia());
                SetCursor(LoadCursorW(
                    nullptr, (g_scrubbing || overSeek) ? IDC_HAND
                             : (g_dragging || !overButton) ? IDC_SIZEWE
                                                           : IDC_ARROW));
                return TRUE;
            }
            return DefWindowProcW(hwnd, msg, wParam, lParam);
        }

        case WM_MOUSEMOVE: {
            if (g_scrubbing) {
                // Capture is held and the window does not move, so client
                // coords stay valid even outside the bar (clamped inside).
                float lx = 0.0f, ly = 0.0f;
                ClientToNotch(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam), lx,
                              ly);
                const MediaState media = SnapshotMedia();
                g_scrubPosSec = SeekPositionAt(lx, media);
                Render();  // preview fill + elapsed/remaining follow
                return 0;
            }
            if (g_pressPending || g_dragging) {
                // Capture is held: screen coords, because the window itself
                // moves under the cursor while dragging.
                POINT pt{};
                GetCursorPos(&pt);
                if (!g_dragging) {
                    const int dx = pt.x - g_pressScreenPt.x;
                    const int dy = pt.y - g_pressScreenPt.y;
                    if (std::max(std::abs(dx), std::abs(dy)) <=
                        kDragThresholdPx) {
                        return 0;  // still a potential click
                    }
                    g_dragging = true;
                    g_pressPending = false;  // release will not click
                    KillTimer(hwnd, kTimerCollapse);
                    if (g_hoverButton != -1) {
                        g_hoverButton = -1;
                        Render();
                    }
                }
                DragMoveTo(pt.x);
                return 0;
            }
            g_hovering = true;
            TRACKMOUSEEVENT tme{};
            tme.cbSize = sizeof(tme);
            tme.dwFlags = TME_LEAVE;
            tme.hwndTrack = hwnd;
            TrackMouseEvent(&tme);
            KillTimer(hwnd, kTimerCollapse);
            const ULONGLONG now = GetTickCount64();
            if (g_slim && !g_animating) {
                // Hovering the slim line brings the pill back, but only
                // after the post-double-click grace period.
                if (now >= g_slimHoverArmAtMs) RestoreFromSlim();
                return 0;
            }
            if (!g_expanded && !g_slim && !g_animating &&
                !g_suppressExpandUntilLeave &&
                now >= g_hoverSuppressUntilMs) {
                Expand();
            }
            if (g_expanded && !g_animating) {
                float lx = 0.0f, ly = 0.0f;
                ClientToNotch(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam), lx, ly);
                const int hover = ButtonAt(lx, ly);
                const bool hoverSeek =
                    hover < 0 && ProgressHitRect().Contains(lx, ly) &&
                    SeekAvailable(SnapshotMedia());
                if (hover != g_hoverButton || hoverSeek != g_hoverSeek) {
                    g_hoverButton = hover;
                    g_hoverSeek = hoverSeek;
                    Render();
                }
            }
            return 0;
        }
        case WM_MOUSELEAVE:
            if (g_dragging || g_pressPending || g_scrubbing)
                return 0;  // capture owns it; never collapse mid-scrub
            g_hovering = false;
            g_suppressExpandUntilLeave = false;
            if (g_hoverButton != -1 || g_hoverSeek) {
                g_hoverButton = -1;
                g_hoverSeek = false;
                Render();
            }
            if (g_expanded && !g_animating) {
                SetTimer(hwnd, kTimerCollapse, kCollapseDelayMs, nullptr);
            }
            return 0;

        case WM_LBUTTONDOWN: {
            float lx = 0.0f, ly = 0.0f;
            ClientToNotch(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam), lx, ly);
            // Control buttons act immediately and are never drag handles.
            if (g_expanded && !g_animating && !g_slim) {
                const int button = ButtonAt(lx, ly);
                if (button == 1) {
                    SendMediaCommandAsync(MediaCommand::Toggle);
                    return 0;
                }
                if (button == 0) {
                    SendMediaCommandAsync(MediaCommand::Previous);
                    return 0;
                }
                if (button == 2) {
                    SendMediaCommandAsync(MediaCommand::Next);
                    return 0;
                }
            }
            // Progress bar: click jumps, drag scrubs. The bar is never a
            // notch drag handle. Preview starts now; the seek itself is
            // sent on release, so a plain click seeks to the click point.
            if (g_expanded && !g_animating && !g_slim &&
                ProgressHitRect().Contains(lx, ly)) {
                const MediaState media = SnapshotMedia();
                if (SeekAvailable(media)) {
                    g_scrubbing = true;
                    g_scrubKey = media.artworkKey;
                    g_scrubPosSec = SeekPositionAt(lx, media);
                    g_hoverSeek = true;
                    if (g_hoverButton != -1) g_hoverButton = -1;
                    KillTimer(hwnd, kTimerCollapse);
                    SetCapture(hwnd);
                    Render();
                    return 0;
                }
                // Seek unsupported / live / no duration: fall through to
                // the normal press handling below, bar stays display-only.
            }
            // Non-button area: record the press and capture. The click
            // (expand/collapse/restore) fires on release only if the
            // press never crossed the drag threshold, so dragging the
            // expanded notch does not collapse it first.
            g_pressPending = true;
            g_dragging = false;
            g_ignoreNextUp = false;
            GetCursorPos(&g_pressScreenPt);
            g_pressCenterDevX = CurrentCenterDevX();
            KillTimer(hwnd, kTimerCollapse);
            SetCapture(hwnd);
            return 0;
        }

        case WM_LBUTTONUP: {
            if (g_scrubbing) {
                g_scrubbing = false;
                if (GetCapture() == hwnd) ReleaseCapture();
                const MediaState media = SnapshotMedia();
                if (SeekAvailable(media) && media.artworkKey == g_scrubKey) {
                    SendSeekAsync(g_scrubPosSec);
                    // Hold the seeked position until polling confirms it,
                    // so the bar does not jump back to the old position.
                    g_seekHoldActive = true;
                    g_seekHoldPosSec = g_scrubPosSec;
                    g_seekHoldKey = g_scrubKey;
                    g_seekHoldAt = std::chrono::steady_clock::now();
                }
                Render();
                return 0;
            }
            if (g_ignoreNextUp) {
                g_ignoreNextUp = false;
                if (GetCapture() == hwnd) ReleaseCapture();
                return 0;
            }
            if (g_dragging) {
                EndDrag();
                if (GetCapture() == hwnd) ReleaseCapture();
                return 0;
            }
            if (!g_pressPending) return 0;
            g_pressPending = false;
            if (GetCapture() == hwnd) ReleaseCapture();
            float lx = 0.0f, ly = 0.0f;
            ClientToNotch(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam), lx, ly);
            if (!PointInNotch(lx, ly)) return 0;
            // Toggle by effective (target) mode, so a click mid-animation
            // reverses it instead of being ignored.
            const bool effSlim = g_animating ? g_animTargetSlim : g_slim;
            const bool effExpanded =
                g_animating ? g_animTargetExpanded : g_expanded;
            if (effSlim) {
                RestoreFromSlim();
            } else if (effExpanded) {
                Collapse();
                g_hoverSuppressUntilMs = GetTickCount64() + 600;
            } else {
                Expand();
            }
            return 0;
        }

        case WM_LBUTTONDBLCLK: {
            float lx = 0.0f, ly = 0.0f;
            ClientToNotch(GET_X_LPARAM(lParam), GET_Y_LPARAM(lParam), lx, ly);
            if (g_expanded && !g_animating && !g_slim) {
                const int button = ButtonAt(lx, ly);
                if (button >= 0) {
                    // Second click on a control: same as a normal click.
                    SendMediaCommandAsync(button == 1   ? MediaCommand::Toggle
                                          : button == 0 ? MediaCommand::Previous
                                                        : MediaCommand::Next);
                    return 0;
                }
                if (ProgressHitRect().Contains(lx, ly)) {
                    // Double-click on the bar seeks; it must not shrink
                    // the notch to the slim line. Start a fresh scrub;
                    // its release sends the seek like a normal click.
                    const MediaState media = SnapshotMedia();
                    if (SeekAvailable(media)) {
                        g_scrubbing = true;
                        g_scrubKey = media.artworkKey;
                        g_scrubPosSec = SeekPositionAt(lx, media);
                        g_hoverSeek = true;
                        g_pressPending = false;
                        g_ignoreNextUp = false;
                        KillTimer(hwnd, kTimerCollapse);
                        SetCapture(hwnd);
                        Render();
                        return 0;
                    }
                }
            }
            // The first click already toggled on its release; retarget the
            // morph from wherever it currently is. The matching release
            // must not toggle again.
            g_pressPending = false;
            g_dragging = false;
            g_ignoreNextUp = true;
            SetCapture(hwnd);
            const bool effSlim = g_animating ? g_animTargetSlim : g_slim;
            if (effSlim) {
                RestoreFromSlim();
            } else {
                ShrinkToSlim();
            }
            return 0;
        }

        case WM_CAPTURECHANGED:
            if (g_dragging) EndDrag();  // persist wherever it ended up
            if (g_scrubbing) {
                // Capture taken away mid-scrub: cancel the preview, do
                // not seek to a position the user never released on.
                g_scrubbing = false;
                Render();
            }
            g_pressPending = false;
            return 0;

        case WM_TIMER:
            if (wParam == kTimerUi) {
                if (g_uiTimerFast) {
                    Render();  // equalizer + progress at ~60 fps while playing
                } else {
                    SYSTEMTIME st{};
                    GetLocalTime(&st);
                    if (st.wMinute != g_lastRenderedMinute) Render();
                }
            } else if (wParam == kTimerAnim) {
                AnimationTick();
            } else if (wParam == kTimerCollapse) {
                KillTimer(hwnd, kTimerCollapse);
                if (g_expanded && !g_hovering && !g_dragging &&
                    !g_pressPending && !g_scrubbing)
                    Collapse();
            }
            return 0;

        case WM_DPICHANGED:
            DiscardDeviceResources();  // DIB/artwork are rebuilt at the new DPI
            ResizeWindow(g_currentW, g_currentH);
            return 0;

        case kTrayMsg:
            if (lParam == WM_RBUTTONUP) {
                ShowTrayMenu();
            } else if (lParam == WM_LBUTTONDBLCLK) {
                if (g_slim) RestoreFromSlim();
                else if (g_expanded) Collapse();
                else Expand();
            }
            return 0;

        case kMediaUpdatedMsg: {
            const MediaState media = SnapshotMedia();
            if (g_scrubbing && media.artworkKey != g_scrubKey) {
                g_scrubbing = false;  // track changed under the scrub
                if (GetCapture() == hwnd) ReleaseCapture();
            }
            if (g_seekHoldActive) {
                const double heldFor =
                    std::chrono::duration<double>(
                        std::chrono::steady_clock::now() - g_seekHoldAt)
                        .count();
                double expected = g_seekHoldPosSec;
                if (media.isPlaying) expected += heldFor;
                const bool confirmed =
                    media.artworkKey == g_seekHoldKey &&
                    std::abs(media.positionSec - expected) < 1.5;
                if (confirmed || heldFor >= 2.0 ||
                    media.artworkKey != g_seekHoldKey) {
                    g_seekHoldActive = false;  // polling is truth again
                }
            }
            UpdateUiTimer();
            Render();
            return 0;
        }

        case WM_DESTROY:
            KillTimer(hwnd, kTimerUi);
            KillTimer(hwnd, kTimerAnim);
            KillTimer(hwnd, kTimerCollapse);
            RemoveTrayIcon();
            g_stopWorker.store(true);
            if (g_workerThread.joinable()) g_workerThread.join();
            DiscardDeviceResources();
            ReleaseDib();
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
    // COM (STA) for WIC on the UI thread; WinRT apartment for completeness
    // (the UI thread itself never calls WinRT).
    CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    try {
        winrt::init_apartment(winrt::apartment_type::single_threaded);
    } catch (...) {
        // UI does not call WinRT directly; continue without it.
    }

    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.style = CS_HREDRAW | CS_VREDRAW | CS_DBLCLKS;
    wc.lpfnWndProc = WndProc;
    wc.hInstance = hInstance;
    wc.hIcon = LoadIconW(nullptr, IDI_APPLICATION);
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = nullptr;  // layered window: nothing to erase
    wc.lpszClassName = kWindowClass;
    if (!RegisterClassExW(&wc)) {
        CoUninitialize();
        return 1;
    }

    g_hwnd = CreateWindowExW(
        WS_EX_LAYERED | WS_EX_TOPMOST | WS_EX_TOOLWINDOW, kWindowClass, kAppName,
        WS_POPUP, 0, 0, static_cast<int>(kCollapsedW + kPadX * 2.0f),
        static_cast<int>(kCollapsedH + kPadBottom), nullptr, nullptr,
        hInstance, nullptr);
    if (!g_hwnd) {
        CoUninitialize();
        return 1;
    }
    ShowWindow(g_hwnd, SW_SHOWNOACTIVATE);
    Render();
    AddTrayIcon();

    g_workerThread = std::thread(MediaWorkerMain);

    MSG msg{};
    while (GetMessageW(&msg, nullptr, 0, 0) > 0) {
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    g_stopWorker.store(true);
    if (g_workerThread.joinable()) g_workerThread.join();
    DiscardDeviceResources();
    ReleaseDib();
    g_formats = TextFormats{};
    g_artworkBitmap.Reset();
    g_wicFactory.Reset();
    g_dwriteFactory.Reset();
    g_d2dFactory.Reset();
    CoUninitialize();
    return static_cast<int>(msg.wParam);
}
