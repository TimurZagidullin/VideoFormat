#define UNICODE
#define _UNICODE
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shlobj.h>
#include <shobjidl.h>

#include "resource.h"

#include <algorithm>
#include <numeric>
#include <set>
#include <cmath>
#include <dwmapi.h>
#include <objidl.h>
// Some Windows SDK versions use unqualified min/max in GDI+ headers.
namespace Gdiplus {
using std::min;
using std::max;
}
#include <gdiplus.h>
#include <cwchar>
#include <iostream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <vector>

namespace {

std::wostringstream status;

constexpr char version[] = "0.4.0";
constexpr DWORD recordingWidth = 1920;
constexpr DWORD normalWidth = 2560;
constexpr DWORD height = 1080;
constexpr wchar_t settingsKey[] = L"Software\\VideoFormat";

struct Monitor {
    std::wstring source;
    std::wstring path;
    std::wstring name;
    bool shared;
};

struct Settings {
    wchar_t monitorPath[128]{};
    DWORD normalHz{};
};

void saveSettings(const Settings& settings) {
    const auto result = RegSetKeyValueW(HKEY_CURRENT_USER, settingsKey, L"Display",
                                        REG_BINARY, &settings, sizeof settings);
    if (result != ERROR_SUCCESS) {
        throw L"Не удалось сохранить настройки VideoFormat.";
    }
}

Settings loadSettings() {
    Settings settings;
    DWORD size = sizeof settings;
    const auto result = RegGetValueW(HKEY_CURRENT_USER, settingsKey, L"Display",
                                     RRF_RT_REG_BINARY, nullptr, &settings, &size);
    if (result != ERROR_SUCCESS || size != sizeof settings || settings.monitorPath[127] != L'\0') {
        return {};
    }
    return settings;
}

std::vector<Monitor> activeMonitors() {
    constexpr UINT32 flags = QDC_ONLY_ACTIVE_PATHS;
    std::vector<DISPLAYCONFIG_PATH_INFO> paths;
    LONG result = ERROR_INSUFFICIENT_BUFFER;
    for (int attempt = 0; attempt < 3 && result == ERROR_INSUFFICIENT_BUFFER; ++attempt) {
        UINT32 pathCount = 0;
        UINT32 modeCount = 0;
        if (GetDisplayConfigBufferSizes(flags, &pathCount, &modeCount) != ERROR_SUCCESS) {
            throw L"Не удалось получить список дисплеев Windows.";
        }
        paths.resize(pathCount);
        std::vector<DISPLAYCONFIG_MODE_INFO> modes(modeCount);
        result = QueryDisplayConfig(flags, &pathCount, paths.data(), &modeCount, modes.data(), nullptr);
        paths.resize(pathCount);
    }
    if (result != ERROR_SUCCESS) {
        throw L"Не удалось прочитать конфигурацию дисплеев Windows.";
    }

    std::vector<Monitor> monitors;
    for (const auto& path : paths) {
        if (!path.targetInfo.targetAvailable) {
            continue;
        }
        // A shared source drives multiple screens in Duplicate mode.
        const auto sourceCount = std::count_if(paths.begin(), paths.end(), [&](const auto& other) {
            return other.sourceInfo.id == path.sourceInfo.id &&
                   other.sourceInfo.adapterId.LowPart == path.sourceInfo.adapterId.LowPart &&
                   other.sourceInfo.adapterId.HighPart == path.sourceInfo.adapterId.HighPart;
        });


        DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
        source.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof source,
                         path.sourceInfo.adapterId, path.sourceInfo.id};
        DISPLAYCONFIG_TARGET_DEVICE_NAME target{};
        target.header = {DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME, sizeof target,
                         path.targetInfo.adapterId, path.targetInfo.id};
        if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS ||
            DisplayConfigGetDeviceInfo(&target.header) != ERROR_SUCCESS) {
            continue;
        }
        const wchar_t* name = target.monitorFriendlyDeviceName[0]
            ? target.monitorFriendlyDeviceName : source.viewGdiDeviceName;
        const wchar_t* key = target.monitorDevicePath[0] ? target.monitorDevicePath : source.viewGdiDeviceName;
        monitors.push_back({source.viewGdiDeviceName, key, name, sourceCount > 1});
    }
    return monitors;
}

std::optional<DEVMODEW> readMode(const Monitor& monitor, DWORD index) {
    DEVMODEW mode{};
    mode.dmSize = sizeof mode;
    if (!EnumDisplaySettingsW(monitor.source.c_str(), index, &mode)) {
        return std::nullopt;
    }
    return mode;
}

struct Resolution {
    DWORD width;
    DWORD height;
    auto operator<=>(const Resolution&) const = default;
};

Resolution dimensions(const DEVMODEW& mode) {
    return {mode.dmPelsWidth, mode.dmPelsHeight};
}

std::wstring label(Resolution size) {
    return std::to_wstring(size.width) + L" × " + std::to_wstring(size.height);
}

std::vector<DEVMODEW> availableModes(const Monitor& monitor, const DEVMODEW& current) {
    std::vector<DEVMODEW> modes;
    for (DWORD i = 0; auto mode = readMode(monitor, i); ++i) {
        if (mode->dmBitsPerPel == current.dmBitsPerPel &&
            mode->dmDisplayOrientation == current.dmDisplayOrientation &&
            mode->dmPelsWidth && mode->dmPelsHeight) {
            modes.push_back(*mode);
        }
    }
    return modes;
}

void switchMode(const Monitor& monitor, Settings& settings, Resolution requested) {
    const auto current = readMode(monitor, ENUM_CURRENT_SETTINGS);
    if (!current) {
        throw L"Не удалось прочитать текущий режим монитора.";
    }
    if (dimensions(*current) == requested) {
        return;
    }
    const Resolution normal{normalWidth, height};
    const DWORD preferred = requested == normal && settings.normalHz
        ? settings.normalHz : current->dmDisplayFrequency;
    auto distance = [preferred](DWORD hz) {
        return hz > preferred ? hz - preferred : preferred - hz;
    };
    std::optional<DEVMODEW> mode;
    for (const auto& candidate : availableModes(monitor, *current)) {
        if (dimensions(candidate) == requested &&
            (!mode || distance(candidate.dmDisplayFrequency) < distance(mode->dmDisplayFrequency))) {
            mode = candidate;
        }
    }
    if (!mode) {
        throw L"Выбранное разрешение стало недоступно.";
    }
    mode->dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL | DM_DISPLAYFREQUENCY;
    const wchar_t* source = monitor.source.c_str();
    const auto test = ChangeDisplaySettingsExW(source, &*mode, nullptr, CDS_TEST, nullptr);
    if (test != DISP_CHANGE_SUCCESSFUL) {
        status << L"Windows отклонила проверку режима. Код " << test << L".\n";
        return;
    }

    if (dimensions(*current) == normal) {
        Settings saved = settings;
        saved.normalHz = current->dmDisplayFrequency;
        saveSettings(saved);
        settings = saved;
    }
    const auto applied = ChangeDisplaySettingsExW(source, &*mode, nullptr, CDS_UPDATEREGISTRY, nullptr);
    if (applied != DISP_CHANGE_SUCCESSFUL) {
        status << L"Windows не применила режим сразу. Код " << applied << L".\n";
        return;
    }

    const auto actual = readMode(monitor, ENUM_CURRENT_SETTINGS);
    if (!actual) {
        throw L"Windows приняла изменение, но прочитать текущий режим не удалось.";
    }
    if (dimensions(*actual) != requested) {
        throw L"Windows применила другое разрешение.";
    }
}

template <typename Interface>
using ComPtr = std::unique_ptr<Interface, decltype([](Interface* object) { object->Release(); })>;

HRESULT saveShortcut(const std::wstring& shortcut, const std::wstring& executable) {
    constexpr int iconIndex = -IDI_VIDEOFORMAT;
    const DWORD attributes = GetFileAttributesW(shortcut.c_str());
    const bool exists = attributes != INVALID_FILE_ATTRIBUTES;
    if (!exists) {
        const DWORD error = GetLastError();
        if (error != ERROR_FILE_NOT_FOUND) {
            return HRESULT_FROM_WIN32(error);
        }
    }

    IShellLinkW* rawLink = nullptr;
    HRESULT result = CoCreateInstance(CLSID_ShellLink, nullptr, CLSCTX_INPROC_SERVER,
                                      IID_PPV_ARGS(&rawLink));
    if (FAILED(result)) {
        return result;
    }
    ComPtr<IShellLinkW> link(rawLink);

    IPersistFile* rawFile = nullptr;
    result = link->QueryInterface(IID_PPV_ARGS(&rawFile));
    if (FAILED(result)) {
        return result;
    }
    ComPtr<IPersistFile> file(rawFile);

    if (exists) {
        result = file->Load(shortcut.c_str(), STGM_READ);
        if (FAILED(result)) {
            return result;
        }
        wchar_t target[32768]{};
        result = link->GetPath(target, static_cast<int>(std::size(target)), nullptr, SLGP_RAWPATH);
        if (result != S_OK) {
            return FAILED(result) ? result : HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS);
        }
        const std::wstring_view targetPath(target);
        const auto separator = targetPath.find_last_of(L"\\/");
        const auto filename = separator == std::wstring_view::npos ? targetPath : targetPath.substr(separator + 1);
        const bool sameTarget = _wcsicmp(target, executable.c_str()) == 0;
        if (!sameTarget && _wcsicmp(filename.data(), L"VideoFormat.exe") != 0) {
            return HRESULT_FROM_WIN32(ERROR_ALREADY_EXISTS);
        }

        wchar_t iconPath[32768]{};
        int currentIndex = 0;
        if (sameTarget &&
            link->GetIconLocation(iconPath, static_cast<int>(std::size(iconPath)), &currentIndex) == S_OK &&
            currentIndex == iconIndex && _wcsicmp(iconPath, executable.c_str()) == 0) {
            return S_FALSE;
        }
    }

    result = link->SetPath(executable.c_str());
    if (SUCCEEDED(result)) {
        result = link->SetIconLocation(executable.c_str(), iconIndex);
    }
    if (SUCCEEDED(result)) {
        result = file->Save(shortcut.c_str(), TRUE);
    }
    if (SUCCEEDED(result)) {
        SHChangeNotify(SHCNE_UPDATEITEM, SHCNF_PATHW, executable.c_str(), nullptr);
        SHChangeNotify(exists ? SHCNE_UPDATEITEM : SHCNE_CREATE, SHCNF_PATHW, shortcut.c_str(), nullptr);
    }
    return result;
}

HRESULT updateDesktopShortcut() {
    std::wstring executable(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, executable.data(), static_cast<DWORD>(executable.size()));
    if (!length || length >= executable.size()) {
        return HRESULT_FROM_WIN32(GetLastError());
    }
    executable.resize(length);

    PWSTR desktop = nullptr;
    const HRESULT result = SHGetKnownFolderPath(FOLDERID_Desktop, 0, nullptr, &desktop);
    const std::wstring shortcut = SUCCEEDED(result) ? std::wstring(desktop) + L"\\VideoFormat.lnk" : L"";
    CoTaskMemFree(desktop);
    return FAILED(result) ? result : saveShortcut(shortcut, executable);
}

void ensureDesktopShortcut() {
    HRESULT result = CoInitializeEx(nullptr, COINIT_APARTMENTTHREADED);
    if (SUCCEEDED(result)) {
        result = updateDesktopShortcut();
        CoUninitialize();
    }
    if (FAILED(result)) {
        status << L"Не удалось настроить ярлык на рабочем столе. Код 0x"
                << std::hex << result << std::dec << L".\n";
    }
}

int checkIconResource() {
    const HMODULE executable = GetModuleHandleW(nullptr);
    for (const int size : {16, 32}) {
        const HANDLE icon = LoadImageW(executable, MAKEINTRESOURCEW(IDI_VIDEOFORMAT),
                                       IMAGE_ICON, size, size, LR_DEFAULTCOLOR);
        if (!icon) {
            const DWORD error = GetLastError();
            std::cerr << "Cannot load the " << size << 'x' << size
                      << " icon resource. Windows error " << error << ".\n";
            return 1;
        }
        DestroyIcon(static_cast<HICON>(icon));
    }
    return 0;
}

using namespace Gdiplus;
constexpr int pageSize = 4;
constexpr wchar_t themeKey[] = L"DarkTheme";
using Favorites = std::set<Resolution>;

bool darkPreference() {
    DWORD dark = 0;
    DWORD length = sizeof dark;
    RegGetValueW(HKEY_CURRENT_USER, settingsKey, themeKey, RRF_RT_REG_DWORD, nullptr, &dark, &length);
    return dark != 0;
}

Favorites readFavorites(const Monitor& monitor) {
    DWORD bytes = 0;
    const auto key = L"Favorites:" + monitor.path;
    if (RegGetValueW(HKEY_CURRENT_USER, settingsKey, key.c_str(), RRF_RT_REG_BINARY,
                     nullptr, nullptr, &bytes) != ERROR_SUCCESS || bytes % sizeof(Resolution) != 0) {
        return {{recordingWidth, height}, {normalWidth, height}};
    }
    std::vector<Resolution> saved(bytes / sizeof(Resolution));
    if (bytes && RegGetValueW(HKEY_CURRENT_USER, settingsKey, key.c_str(), RRF_RT_REG_BINARY,
                              nullptr, saved.data(), &bytes) != ERROR_SUCCESS) {
        throw L"Не удалось прочитать избранное.";
    }
    return Favorites(saved.begin(), saved.end());
}

struct WindowState {
    Settings settings = loadSettings();
    bool dark = darkPreference();
    bool smokeTest = false;
    bool all = false;
    int fullHeight = 0;
    int page = 0;
    std::optional<Monitor> selected;
    std::optional<DEVMODEW> current;
    Favorites favorites;
    std::vector<Resolution> resolutions;
    std::vector<Resolution> visible;
    std::wstring error;

    void filter() {
        visible.clear();
        for (auto size : resolutions) {
            if (all || favorites.contains(size)) {
                visible.push_back(size);
            }
        }
        page = std::clamp(page, 0, lastPage());
    }

    int lastPage() const {
        return visible.empty() ? 0 : (static_cast<int>(visible.size()) - 1) / pageSize;
    }

    void toggle(Resolution size) {
        auto updated = favorites;
        if (!updated.erase(size)) {
            updated.insert(size);
        }
        const std::vector<Resolution> values(updated.begin(), updated.end());
        const auto key = L"Favorites:" + selected->path;
        if (RegSetKeyValueW(HKEY_CURRENT_USER, settingsKey, key.c_str(), REG_BINARY, values.data(),
                            static_cast<DWORD>(values.size() * sizeof(Resolution))) != ERROR_SUCCESS) {
            throw L"Не удалось сохранить избранное.";
        }
        favorites = std::move(updated);
    }
};

void selectDisplay(WindowState& state, const Monitor& monitor) {
    if (_wcsicmp(state.settings.monitorPath, monitor.path.c_str()) != 0) {
        Settings updated{};
        wcscpy_s(updated.monitorPath, std::size(updated.monitorPath), monitor.path.c_str());
        saveSettings(updated);
        state.settings = updated;
    }
    state.page = 0;
    state.all = false;
}

void refresh(WindowState& state) {
    state.resolutions.clear();
    state.current.reset();
    state.selected.reset();
    state.error.clear();
    try {
        const auto displays = activeMonitors();
        for (const auto& monitor : displays) {
            if (_wcsicmp(state.settings.monitorPath, monitor.path.c_str()) == 0) {
                state.selected = monitor;
                break;
            }
        }
        if (!state.selected && displays.size() == 1) {
            state.selected = displays.front();
        }
        if (!state.selected) {
            state.error = displays.empty() ? L"Нет активных экранов" : L"Выберите монитор вверху";
            return;
        }
        const auto& display = *state.selected;
        state.current = readMode(display, ENUM_CURRENT_SETTINGS);
        if (!state.current) {
            throw L"Не удалось прочитать режим экрана.";
        }
        state.favorites = readFavorites(display);
        std::set<Resolution, std::greater<>> unique;
        for (const auto& mode : availableModes(display, *state.current)) {
            unique.insert(dimensions(mode));
        }
        state.resolutions.assign(unique.begin(), unique.end());
        if (unique.empty()) {
            state.error = L"Драйвер не вернул режимы экрана";
        }
    } catch (const wchar_t* message) {
        state.error = message;
    }
}

void monitorMenu(HWND window, WindowState& state) {
    const auto displays = activeMonitors();
    if (displays.empty()) {
        refresh(state);
        return;
    }
    const auto menu = CreatePopupMenu();
    if (!menu) {
        throw L"Не удалось открыть список мониторов.";
    }
    for (size_t i = 0; i < displays.size(); ++i) {
        const auto& monitor = displays[i];
        auto text = std::to_wstring(i + 1) + L"   " + monitor.name;
        if (const auto mode = readMode(monitor, ENUM_CURRENT_SETTINGS)) {
            text += L"    " + label(dimensions(*mode));
        }
        if (monitor.shared) {
            text += L"   (дублирование)";
        }
        const bool active = state.selected && monitor.path == state.selected->path;
        AppendMenuW(menu, MF_STRING | (active ? MF_CHECKED : 0), i + 1, text.c_str());
    }
    RECT rect{};
    GetWindowRect(GetDlgItem(window, IDC_MONITOR), &rect);
    const int choice = TrackPopupMenu(menu, TPM_RETURNCMD | TPM_NONOTIFY, rect.left, rect.bottom,
                                      0, window, nullptr);
    DestroyMenu(menu);
    if (choice > 0) {
        selectDisplay(state, displays[choice - 1]);
    }
    refresh(state);
}

void applyResolution(HWND window, WindowState& state, Resolution size) {
    if (!state.selected) {
        return;
    }
    const Monitor original = *state.selected;
    if (original.shared && MessageBoxW(window,
        L"Экраны дублируются. Изменить разрешение на обоих экранах?",
        L"VideoFormat", MB_YESNO | MB_ICONQUESTION | MB_DEFBUTTON2) != IDYES) {
        return;
    }
    const auto displays = activeMonitors();
    for (const auto& display : displays) {
        if (display.path == original.path && display.shared == original.shared) {
            if (_wcsicmp(state.settings.monitorPath, display.path.c_str()) != 0) {
                const bool all = state.all;
                selectDisplay(state, display);
                state.all = all;
            }
            status.str(L"");
            switchMode(display, state.settings, size);
            if (!status.str().empty()) {
                MessageBoxW(window, status.str().c_str(), L"VideoFormat", MB_ICONWARNING);
            }
            return;
        }
    }
    throw L"Состав экранов изменился. Выберите монитор снова.";
}

struct Palette {
    DWORD background, surface, ink, muted, accent, tint, star;
};

Palette colors(bool dark) {
    return dark ? Palette{0xff10131c, 0xff1d2230, 0xfff4f6ff, 0xffabb4ca, 0xffa4afff, 0xff293255, 0xffffc45c}
                : Palette{0xfff3f5fa, 0xffffffff, 0xff171d32, 0xff59657d, 0xff4444cf, 0xffe2e6ff, 0xffc88205};
}

void rounded(Graphics& graphics, const RectF& box, float radius, const Brush& brush) {
    GraphicsPath path;
    const float d = radius * 2;
    path.AddArc(box.X, box.Y, d, d, 180, 90);
    path.AddArc(box.GetRight()-d, box.Y, d, d, 270, 90);
    path.AddArc(box.GetRight()-d, box.GetBottom()-d, d, d, 0, 90);
    path.AddArc(box.X, box.GetBottom()-d, d, d, 90, 90);
    path.CloseFigure();
    graphics.FillPath(&brush, &path);
}

void drawText(Graphics& graphics, const std::wstring& text, RectF box, float size,
              DWORD color, bool bold = false, bool centered = false) {
    Font font(L"Segoe UI", size, bold ? FontStyleBold : FontStyleRegular, UnitPixel);
    SolidBrush brush{Color(color)};
    StringFormat format;
    format.SetLineAlignment(StringAlignmentCenter);
    format.SetAlignment(centered ? StringAlignmentCenter : StringAlignmentNear);
    format.SetFormatFlags(StringFormatFlagsNoWrap);
    format.SetTrimming(StringTrimmingEllipsisCharacter);
    graphics.DrawString(text.c_str(), -1, &font, box, &format, &brush);
}

void drawStar(Graphics& graphics, float x, float y, float radius, DWORD color, bool filled) {
    PointF points[10];
    for (int i = 0; i < 10; ++i) {
        const float angle = 0.62831853f * i;
        const float distance = i % 2 ? radius * 0.51f : radius;
        points[i] = PointF(x + distance * std::sin(angle), y - distance * std::cos(angle));
    }
    Pen outline(Color(color), radius * 0.14f);
    outline.SetLineJoin(LineJoinRound);
    SolidBrush brush{Color(color)};
    if (filled) {
        graphics.FillPolygon(&brush, points, 10);
    }
    graphics.DrawPolygon(&outline, points, 10);
}

void drawButton(const DRAWITEMSTRUCT& item, const WindowState& state) {
    const auto c = colors(state.dark);
    const int id = item.CtlID;
    const float scale = item.rcItem.bottom / (id >= IDC_ROW ? 54.f : 40.f);
    const float w = item.rcItem.right / scale;
    const float h = item.rcItem.bottom / scale;
    Graphics g(item.hDC);
    g.ScaleTransform(scale, scale);
    g.SetSmoothingMode(SmoothingModeAntiAlias);
    g.SetTextRenderingHint(TextRenderingHintClearTypeGridFit);
    g.Clear(Color(c.background));
    const bool star = id >= IDC_STAR;
    const int index = state.page * pageSize + id - (star ? IDC_STAR : IDC_ROW);
    const bool row = id >= IDC_ROW && index >= 0 && index < static_cast<int>(state.visible.size());
    const bool active = row && state.current && dimensions(*state.current) == state.visible[index];
    const bool theme = id == IDC_DARK || id == IDC_LIGHT;
    const bool chosen = (id == IDC_DARK && state.dark) || (id == IDC_LIGHT && !state.dark) ||
                        (id == IDC_FAVORITES && !state.all) || (id == IDC_ALL && state.all);
    const DWORD foreground = chosen || active ? c.accent : c.ink;
    const DWORD fill = (item.itemState & ODS_SELECTED) || active || chosen ? c.tint : c.surface;
    SolidBrush surface{Color(fill)};
    const bool left = id == IDC_LIGHT || (row && !star);
    const bool right = id == IDC_DARK || star;
    rounded(g, RectF(right ? -14.f : 0.f, 0, w + (left || right ? 14.f : 0.f), h), 12, surface);
    Pen pen(Color(foreground), 1.8f);
    pen.SetLineJoin(LineJoinRound);
    const float x = w / 2, y = h / 2;
    if (theme) {
        if (id == IDC_LIGHT) {
            g.DrawEllipse(&pen, x-4.5f, y-4.5f, 9.f, 9.f);
            for (int i = 0; i < 8; ++i) {
                const float a = i * 0.78539816f;
                const float dx = std::cos(a), dy = std::sin(a);
                g.DrawLine(&pen, x+7*dx, y+7*dy, x+10*dx, y+10*dy);
            }
        } else {
            SolidBrush moon{Color(foreground)};
            g.FillEllipse(&moon, x-9, y-9, 18.f, 18.f);
            g.FillEllipse(&surface, x-3, y-12, 16.f, 16.f);
        }
    } else if (id == IDC_MONITOR) {
        g.DrawRectangle(&pen, 13, 12, 19, 13);
        g.DrawLine(&pen, 18, 29, 27, 29);
        drawText(g, state.selected ? state.selected->name : L"Выберите монитор", {41, 0, w-75, h}, 15, c.ink, true);
        g.DrawLine(&pen, w-25, y-2, w-20, y+3);
        g.DrawLine(&pen, w-20, y+3, w-15, y-2);
    } else if (id == IDC_PREV || id == IDC_NEXT) {
        const float dir = id == IDC_PREV ? -1.f : 1.f;
        g.DrawLine(&pen, x-dir*3, y-6, x+dir*3, y);
        g.DrawLine(&pen, x+dir*3, y, x-dir*3, y+6);
    } else if (id == IDC_FAVORITES || id == IDC_ALL) {
        drawText(g, id == IDC_ALL ? L"Все разрешения" : L"Избранное", {0,0,w,h}, 14,
                 chosen ? c.accent : c.muted, chosen, true);
    } else if (row) {
        const auto size = state.visible[index];
        if (star) {
            const bool pinned = state.favorites.contains(size);
            drawStar(g, x, y, 10, pinned ? c.star : c.muted, pinned);
        } else {
            const float ratio = static_cast<float>(size.width) / size.height;
            const float rw = std::min(32.f, 19.f * ratio);
            const float rh = rw / ratio;
            g.DrawRectangle(&pen, 31-rw/2, y-rh/2, rw, rh);
            drawText(g, label(size), {56,0,w-160,h}, 17, foreground, true);
            const DWORD divisor = std::gcd(size.width, size.height);
            const auto aspect = std::to_wstring(size.width/divisor) + L":" + std::to_wstring(size.height/divisor);
            drawText(g, aspect, {w-110,0,76,h}, 13, c.muted, false, true);
            if (active) {
                g.DrawLine(&pen, w-25,y,w-20,y+5);
                g.DrawLine(&pen, w-20,y+5,w-11,y-6);
            }
        }
    }
    if ((item.itemState & ODS_FOCUS) && !(item.itemState & ODS_NOFOCUSRECT)) {
        Pen focus(Color(c.accent), 1.2f);
        focus.SetDashStyle(DashStyleDot);
        g.DrawRectangle(&focus, 4.f, 4.f, w-8, h-8);
    }
}

void paintWindow(HWND window, const WindowState& state) {
    PAINTSTRUCT paint{};
    HDC dc = BeginPaint(window, &paint);
    RECT client{};
    GetClientRect(window, &client);
    HDC buffer = CreateCompatibleDC(dc);
    HBITMAP image = CreateCompatibleBitmap(dc, client.right, client.bottom);
    const auto previous = SelectObject(buffer, image);
    const auto c = colors(state.dark);
    {
        Graphics g(buffer);
        g.Clear(Color(c.background));
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        g.SetTextRenderingHint(TextRenderingHintClearTypeGridFit);
        g.ScaleTransform(client.right / 500.f, state.fullHeight / 520.f);
        LinearGradientBrush banner(PointF(20,80), PointF(475,180), Color(0xff252359), Color(0xff6353ec));
        rounded(g, {21, 76, 458, 109}, 18, banner);
        // Keep the decorative waves away from the mode label.
        for (int i = 0; i < 16; ++i) {
            Pen wave(Color(112, 163, 213, 255), 1.15f);
            g.DrawBezier(&wave, 268, 179-i*2, 340, 170-i*7, 393, 82+i*7, 473, 91+i*3);
        }
        const auto title = state.current ? label(dimensions(*state.current)) : L"Выберите экран";
        drawText(g, title, {42,88,410,52}, 31, 0xffffffff, true);
        std::wstring subtitle = L"Текущее разрешение";
        if (state.current) {
            subtitle += L"   ·   " + std::to_wstring(state.current->dmDisplayFrequency) + L" Гц";
        }
        drawText(g, subtitle, {43,139,416,30}, 14, 0xffe0e2ff);
        if (state.lastPage()) {
            auto page = std::to_wstring(state.page+1) + L" / " + std::to_wstring(state.lastPage()+1);
            drawText(g, page, {334,200,60,42}, 13, c.muted, false, true);
        }
        if (state.visible.empty()) {
            if (!state.error.empty()) {
                drawText(g, state.error, {24,298,452,42}, 15, c.muted, false, true);
            } else {
                drawStar(g, 250, 302, 15, c.star, false);
                drawText(g, L"Добавьте разрешения в избранное", {20,324,460,34}, 17, c.ink, true, true);
                drawText(g, L"Нажмите звезду во вкладке «Все разрешения»", {20,358,460,30}, 14, c.muted, false, true);
            }
        }
    }
    BitBlt(dc, 0, 0, client.right, client.bottom, buffer, 0, 0, SRCCOPY);
    SelectObject(buffer, previous);
    DeleteObject(image);
    DeleteDC(buffer);
    EndPaint(window, &paint);
}

void updateWindow(HWND window, WindowState& state) {
    state.filter();
    for (int row = 0; row < pageSize; ++row) {
        const int index = state.page * pageSize + row;
        HWND button = GetDlgItem(window, IDC_ROW + row);
        HWND star = GetDlgItem(window, IDC_STAR + row);
        const bool present = index < static_cast<int>(state.visible.size());
        if (present) {
            const auto size = state.visible[index];
            SetWindowTextW(button, label(size).c_str());
            SetWindowTextW(star, state.favorites.contains(size) ? L"Убрать из избранного" : L"В избранное");
        }
        ShowWindow(button, present ? SW_SHOWNA : SW_HIDE);
        ShowWindow(star, present ? SW_SHOWNA : SW_HIDE);
    }
    for (int id : {IDC_NEXT, IDC_PREV}) {
        ShowWindow(GetDlgItem(window, id), state.lastPage() ? SW_SHOWNA : SW_HIDE);
    }
    // Retain room for navigation when paging through a long list.
    const int rows = state.visible.empty() ? 3 : std::min(pageSize, static_cast<int>(state.visible.size()));
    const int desired = state.fullHeight - MulDiv(state.fullHeight, (pageSize - rows) * 34, 288);
    RECT client{}, outer{};
    GetClientRect(window, &client);
    if (client.bottom != desired) {
        GetWindowRect(window, &outer);
        const int newHeight = outer.bottom - outer.top + desired - client.bottom;
        MONITORINFO info{};
        info.cbSize = sizeof info;
        if (GetMonitorInfoW(MonitorFromWindow(window, MONITOR_DEFAULTTONEAREST), &info)) {
            outer.top = std::max(info.rcWork.top, std::min(outer.top, info.rcWork.bottom - newHeight));
        }
        SetWindowPos(window, nullptr, outer.left, outer.top, outer.right - outer.left, newHeight,
                     SWP_NOZORDER | SWP_NOACTIVATE);
    }
    BOOL dark = state.dark;
    DwmSetWindowAttribute(window, 20, &dark, sizeof dark);
    RedrawWindow(window, nullptr, nullptr, RDW_INVALIDATE | RDW_ALLCHILDREN);
}

void handleAction(HWND window, WindowState& state, int id) {
    if (id == IDC_LIGHT || id == IDC_DARK) {
        const DWORD dark = id == IDC_DARK;
        if (RegSetKeyValueW(HKEY_CURRENT_USER, settingsKey, themeKey, REG_DWORD, &dark, sizeof dark) != ERROR_SUCCESS) {
            throw L"Не удалось сохранить тему.";
        }
        state.dark = dark != 0;
    } else if (id == IDC_MONITOR) {
        monitorMenu(window, state);
    } else if (id == IDC_FAVORITES || id == IDC_ALL) {
        state.all = id == IDC_ALL;
        state.page = 0;
    } else if (id == IDC_PREV || id == IDC_NEXT) {
        state.page += id == IDC_NEXT ? 1 : -1;
    } else if (id >= IDC_ROW && id < IDC_STAR + pageSize) {
        const bool star = id >= IDC_STAR;
        const int index = state.page * pageSize + id - (star ? IDC_STAR : IDC_ROW);
        if (index >= static_cast<int>(state.visible.size())) {
            return;
        }
        if (star) {
            state.toggle(state.visible[index]);
        } else {
            applyResolution(window, state, state.visible[index]);
            refresh(state);
        }
    }
}

INT_PTR CALLBACK dialogProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    auto* state = reinterpret_cast<WindowState*>(GetWindowLongPtrW(window, DWLP_USER));
    if (message == WM_INITDIALOG) {
        state = reinterpret_cast<WindowState*>(lParam);
        SetWindowLongPtrW(window, DWLP_USER, lParam);
        RECT initial{};
        GetClientRect(window, &initial);
        state->fullHeight = initial.bottom;
        const auto icon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDI_VIDEOFORMAT));
        SendMessageW(window, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(icon));
        SendMessageW(window, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(icon));
        if (state->smokeTest) {
            state->resolutions = {{2560,1080}, {1920,1080}, {1280,720}, {1024,768}, {800,600}};
            state->favorites = {{1920,1080}};
            updateWindow(window, *state);
            bool ready = state->visible.size() == 1 && GetDlgItem(window, IDC_MONITOR) &&
                         GetDlgItem(window, IDC_LIGHT) && GetDlgItem(window, IDC_DARK);
            state->all = true;
            state->page = 1;
            updateWindow(window, *state);
            ready = ready && state->visible.size() == 5 && state->lastPage() == 1;
            EndDialog(window, ready ? 0 : 1);
            return TRUE;
        }
        refresh(*state);
        updateWindow(window, *state);
        return TRUE;
    }
    if (!state) {
        return FALSE;
    }
    switch (message) {
    case WM_ERASEBKGND:
        return TRUE;
    case WM_PAINT:
        paintWindow(window, *state);
        return TRUE;
    case WM_DRAWITEM:
        if (!wParam) {
            return FALSE;
        }
        drawButton(*reinterpret_cast<DRAWITEMSTRUCT*>(lParam), *state);
        return TRUE;
    case WM_CLOSE:
        EndDialog(window, 0);
        return TRUE;
    case WM_DISPLAYCHANGE:
        PostMessageW(window, WM_APP, 0, 0);
        return TRUE;
    case WM_APP:
        refresh(*state);
        updateWindow(window, *state);
        return TRUE;
    case WM_MOUSEWHEEL:
        state->page += GET_WHEEL_DELTA_WPARAM(wParam) < 0 ? 1 : -1;
        updateWindow(window, *state);
        return TRUE;
    case WM_COMMAND: {
        int id = LOWORD(wParam);
        if (id == IDCANCEL) {
            EndDialog(window, 0);
            return TRUE;
        }
        if (id == IDOK) {
            id = GetDlgCtrlID(GetFocus());
        }
        if (HIWORD(wParam) != BN_CLICKED) {
            return FALSE;
        }
        try {
            handleAction(window, *state, id);
        } catch (const wchar_t* error) {
            MessageBoxW(window, error, L"VideoFormat", MB_ICONWARNING);
            refresh(*state);
        }
        updateWindow(window, *state);
        return TRUE;
    }
    default:
        return FALSE;
    }
}

} // namespace

int main(int argc, char* argv[]) {
    const std::string_view command = argc == 2 ? argv[1] : "";
    if (command == "--version") {
        std::cout << "VideoFormat " << version << '\n';
        return 0;
    }
    if (command == "--check-icon") {
        return checkIconResource();
    }

    SetProcessDPIAware();
    WindowState state;
    state.smokeTest = command == "--check-ui";
    HANDLE instance = nullptr;
    if (!state.smokeTest) {
        instance = CreateMutexW(nullptr, FALSE, L"Local\\VideoFormat");
        if (!instance || GetLastError() == ERROR_ALREADY_EXISTS) {
            if (HWND previous = FindWindowW(L"#32770", L"VideoFormat")) {
                ShowWindow(previous, SW_RESTORE);
                SetForegroundWindow(previous);
            }
            if (instance) {
                CloseHandle(instance);
            }
            return 1;
        }
        ensureDesktopShortcut();
        if (!status.str().empty()) {
            MessageBoxW(nullptr, status.str().c_str(), L"VideoFormat", MB_ICONWARNING);
        }
    }
    Gdiplus::GdiplusStartupInput input;
    ULONG_PTR token = 0;
    if (Gdiplus::GdiplusStartup(&token, &input, nullptr) != Gdiplus::Ok) {
        return 1;
    }
    const auto result = DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_MAIN),
                                        nullptr, dialogProc, reinterpret_cast<LPARAM>(&state));
    Gdiplus::GdiplusShutdown(token);
    if (instance) {
        CloseHandle(instance);
    }
    return result == 0 ? 0 : 1;
}
