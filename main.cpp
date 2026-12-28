#define UNICODE
#define _UNICODE
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#include <shlobj.h>
#include <shobjidl.h>

#include "resource.h"

#include <algorithm>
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

constexpr char version[] = "0.3.0";
constexpr DWORD recordingWidth = 1920;
constexpr DWORD normalWidth = 2560;
constexpr DWORD height = 1080;
constexpr wchar_t settingsKey[] = L"Software\\VideoFormat";

struct Monitor {
    std::wstring source;
    std::wstring path;
    std::wstring name;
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

bool isInternal(DISPLAYCONFIG_VIDEO_OUTPUT_TECHNOLOGY output) {
    return output == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_INTERNAL ||
           output == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_LVDS ||
           output == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_DISPLAYPORT_EMBEDDED ||
           output == DISPLAYCONFIG_OUTPUT_TECHNOLOGY_UDI_EMBEDDED;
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
        if (!path.targetInfo.targetAvailable || isInternal(path.targetInfo.outputTechnology)) {
            continue;
        }
        // A shared source drives multiple screens in Duplicate mode.
        const auto sourceCount = std::count_if(paths.begin(), paths.end(), [&](const auto& other) {
            return other.sourceInfo.id == path.sourceInfo.id &&
                   other.sourceInfo.adapterId.LowPart == path.sourceInfo.adapterId.LowPart &&
                   other.sourceInfo.adapterId.HighPart == path.sourceInfo.adapterId.HighPart;
        });
        if (sourceCount != 1) {
            continue;
        }

        DISPLAYCONFIG_SOURCE_DEVICE_NAME source{};
        source.header = {DISPLAYCONFIG_DEVICE_INFO_GET_SOURCE_NAME, sizeof source,
                         path.sourceInfo.adapterId, path.sourceInfo.id};
        DISPLAYCONFIG_TARGET_DEVICE_NAME target{};
        target.header = {DISPLAYCONFIG_DEVICE_INFO_GET_TARGET_NAME, sizeof target,
                         path.targetInfo.adapterId, path.targetInfo.id};
        if (DisplayConfigGetDeviceInfo(&source.header) != ERROR_SUCCESS ||
            DisplayConfigGetDeviceInfo(&target.header) != ERROR_SUCCESS ||
            target.monitorDevicePath[0] == L'\0') {
            continue;
        }
        const wchar_t* name = target.monitorFriendlyDeviceName[0]
            ? target.monitorFriendlyDeviceName : source.viewGdiDeviceName;
        monitors.push_back({source.viewGdiDeviceName, target.monitorDevicePath, name});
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

std::optional<DEVMODEW> findMode(const Monitor& monitor, DWORD width,
                               const DEVMODEW& current, DWORD preferredHz) {
    std::optional<DEVMODEW> best;
    auto distance = [preferredHz](DWORD hz) {
        return hz > preferredHz ? hz - preferredHz : preferredHz - hz;
    };
    for (DWORD index = 0; auto mode = readMode(monitor, index); ++index) {
        if (mode->dmPelsWidth != width || mode->dmPelsHeight != height ||
            mode->dmBitsPerPel != current.dmBitsPerPel ||
            mode->dmDisplayOrientation != current.dmDisplayOrientation) {
            continue;
        }
        if (!best || distance(mode->dmDisplayFrequency) < distance(best->dmDisplayFrequency) ||
            (distance(mode->dmDisplayFrequency) == distance(best->dmDisplayFrequency) &&
             mode->dmDisplayFrequency < best->dmDisplayFrequency)) {
            best = mode;
        }
    }
    return best;
}

void showMode(const DEVMODEW& mode) {
    status << mode.dmPelsWidth << L"×" << mode.dmPelsHeight
               << L", " << mode.dmDisplayFrequency << L" Гц";
}

void switchMode(const Monitor& monitor, Settings& settings, DWORD width) {
    const auto current = readMode(monitor, ENUM_CURRENT_SETTINGS);
    if (!current) {
        throw L"Не удалось прочитать текущий режим монитора.";
    }

    const bool fromNormal = current->dmPelsWidth == normalWidth && current->dmPelsHeight == height;
    const DWORD preferredHz = !fromNormal && width == normalWidth && settings.normalHz
        ? settings.normalHz : current->dmDisplayFrequency;
    if (current->dmPelsWidth == width && current->dmPelsHeight == height &&
        current->dmDisplayFrequency == preferredHz) {
        status << L"Этот режим уже включён.\n";
        return;
    }

    auto mode = findMode(monitor, width, *current, preferredHz);
    if (!mode) {
        throw L"Драйвер монитора не предлагает это разрешение.";
    }
    mode->dmFields = DM_PELSWIDTH | DM_PELSHEIGHT | DM_BITSPERPEL | DM_DISPLAYFREQUENCY;
    const wchar_t* source = monitor.source.c_str();
    const auto test = ChangeDisplaySettingsExW(source, &*mode, nullptr, CDS_TEST, nullptr);
    if (test != DISP_CHANGE_SUCCESSFUL) {
        status << L"Windows отклонила проверку режима. Код " << test << L".\n";
        return;
    }

    if (fromNormal && width == recordingWidth) {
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
    status << L"Текущий режим — ";
    showMode(*actual);
    status << L".\n";
    if (actual->dmPelsWidth != width || actual->dmPelsHeight != height) {
        status << L"Разрешение отличается от выбранного.\n";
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

constexpr COLORREF ink = RGB(32, 38, 49);
constexpr COLORREF muted = RGB(89, 99, 116);
constexpr COLORREF accent = RGB(208, 56, 43);

struct WindowState {
    Settings settings = loadSettings();
    std::vector<Monitor> monitors;
    DWORD currentWidth = 0;
    HFONT heading = nullptr;
    bool smokeTest = false;
};

void drawCard(const DRAWITEMSTRUCT& item, const WindowState& state) {
    const bool recording = item.CtlID == IDC_RECORD;
    const bool selected = state.currentWidth == (recording ? recordingWidth : normalWidth);
    const bool disabled = item.itemState & ODS_DISABLED;
    const bool pressed = item.itemState & ODS_SELECTED;
    const COLORREF line = selected ? accent : RGB(208, 215, 225);
    const COLORREF fill = pressed ? RGB(232, 236, 242) :
                          selected ? RGB(255, 242, 238) : RGB(248, 249, 252);
    const COLORREF text = disabled ? RGB(147, 156, 169) : selected ? accent : ink;
    HDC dc = item.hDC;
    const RECT bounds = item.rcItem;
    const int width = bounds.right;
    const int heightPx = bounds.bottom;
    const int center = width / 2;
    const int stroke = std::max(2, width / 94);
    const int saved = SaveDC(dc);
    FillRect(dc, &bounds, static_cast<HBRUSH>(GetStockObject(WHITE_BRUSH)));
    SelectObject(dc, GetStockObject(DC_BRUSH));
    SetDCBrushColor(dc, fill);
    HPEN border = CreatePen(PS_SOLID, selected ? stroke : 1, line);
    SelectObject(dc, border);
    RoundRect(dc, 2, 2, width - 2, heightPx - 2, width / 8, width / 8);

    // Keep both display outlines at the same height to show their aspect ratios.
    const int frameHeight = heightPx / 5;
    const int half = MulDiv(frameHeight, recording ? 1920 : 2560, 2160);
    const int top = heightPx / 7;
    HPEN frame = CreatePen(PS_SOLID, stroke, text);
    SelectObject(dc, frame);
    RoundRect(dc, center - half, top, center + half, top + frameHeight, 4 * stroke, 4 * stroke);
    if (recording) {
        SetDCBrushColor(dc, text);
        const int radius = frameHeight / 9;
        Ellipse(dc, center - radius, top + frameHeight / 2 - radius,
                center + radius, top + frameHeight / 2 + radius);
    }

    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, text);
    SelectObject(dc, state.heading);
    RECT title{0, heightPx * 40 / 100, width, heightPx * 66 / 100};
    constexpr UINT flags = DT_CENTER | DT_VCENTER | DT_SINGLELINE;
    DrawTextW(dc, recording ? L"1920 × 1080" : L"2560 × 1080", -1, &title, flags);
    SelectObject(dc, reinterpret_cast<HFONT>(SendMessageW(item.hwndItem, WM_GETFONT, 0, 0)));
    SetTextColor(dc, disabled ? text : muted);
    RECT caption{0, heightPx * 65 / 100, width, heightPx * 90 / 100};
    DrawTextW(dc, recording ? L"Для записи" : L"Обычный режим", -1, &caption, flags);
    if ((item.itemState & ODS_FOCUS) && !(item.itemState & ODS_NOFOCUSRECT)) {
        RECT focus = bounds;
        InflateRect(&focus, -4 * stroke, -4 * stroke);
        DrawFocusRect(dc, &focus);
    }
    RestoreDC(dc, saved);
    DeleteObject(frame);
    DeleteObject(border);
}

void setCurrent(HWND window, WindowState& state, const DEVMODEW* mode) {
    state.currentWidth = mode && mode->dmPelsHeight == height ? mode->dmPelsWidth : 0;
    for (int id : {IDC_RECORD, IDC_NORMAL}) {
        HWND button = GetDlgItem(window, id);
        EnableWindow(button, mode != nullptr);
        InvalidateRect(button, nullptr, FALSE);
    }
}

void refresh(HWND window, WindowState& state) {
    HWND combo = GetDlgItem(window, IDC_MONITOR);
    SendMessageW(combo, CB_RESETCONTENT, 0, 0);
    setCurrent(window, state, nullptr);
    state.monitors = activeMonitors();
    int selected = state.monitors.size() == 1 ? 0 : -1;
    for (size_t i = 0; i < state.monitors.size(); ++i) {
        const auto& monitor = state.monitors[i];
        const auto label = monitor.name + L"   ·   " + monitor.source.substr(monitor.source.find_last_of(L'\\') + 1);
        SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label.c_str()));
        if (_wcsicmp(state.settings.monitorPath, monitor.path.c_str()) == 0) {
            selected = static_cast<int>(i);
        }
    }
    EnableWindow(combo, !state.monitors.empty());
    if (selected < 0) {
        const bool empty = state.monitors.empty();
        const wchar_t* prompt = empty ? L"Монитор не найден" : L"Выберите монитор";
        const auto index = SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(prompt));
        SendMessageW(combo, CB_SETCURSEL, index, 0);
        status << (empty ? L"Подключите монитор и выберите «Расширить» или «Только второй экран» в Win + P."
                         : L"Выберите внешний монитор в списке.");
        return;
    }
    SendMessageW(combo, CB_SETCURSEL, selected, 0);
    const auto current = readMode(state.monitors[selected], ENUM_CURRENT_SETTINGS);
    if (!current) {
        throw L"Не удалось прочитать режим. Обновите список.";
    }
    setCurrent(window, state, &*current);
    status << L"Сейчас   ·   ";
    showMode(*current);
}

void selectMode(HWND window, WindowState& state, int id) {
    const auto index = SendDlgItemMessageW(window, IDC_MONITOR, CB_GETCURSEL, 0, 0);
    if (index < 0 || static_cast<size_t>(index) >= state.monitors.size()) {
        refresh(window, state);
        return;
    }
    const auto path = state.monitors[index].path;
    const auto connected = activeMonitors();
    const auto monitor = std::find_if(connected.begin(), connected.end(), [&](const Monitor& entry) {
        return entry.path == path;
    });
    if (monitor == connected.end()) {
        setCurrent(window, state, nullptr);
        throw L"Монитор отключён. Обновите список.";
    }
    if (_wcsicmp(path.c_str(), state.settings.monitorPath) != 0) {
        Settings selected{};
        wcscpy_s(selected.monitorPath, std::size(selected.monitorPath), path.c_str());
        saveSettings(selected);
        state.settings = selected;
    }
    if (id == IDC_MONITOR) {
        refresh(window, state);
        return;
    }
    switchMode(*monitor, state.settings, id == IDC_RECORD ? recordingWidth : normalWidth);
    const auto actual = readMode(*monitor, ENUM_CURRENT_SETTINGS);
    setCurrent(window, state, actual ? &*actual : nullptr);
}

INT_PTR CALLBACK dialogProc(HWND window, UINT message, WPARAM wParam, LPARAM lParam) {
    auto* state = reinterpret_cast<WindowState*>(GetWindowLongPtrW(window, DWLP_USER));
    if (message == WM_INITDIALOG) {
        state = reinterpret_cast<WindowState*>(lParam);
        SetWindowLongPtrW(window, DWLP_USER, lParam);
        const auto icon = LoadIconW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDI_VIDEOFORMAT));
        SendMessageW(window, WM_SETICON, ICON_BIG, reinterpret_cast<LPARAM>(icon));
        SendMessageW(window, WM_SETICON, ICON_SMALL, reinterpret_cast<LPARAM>(icon));
        LOGFONTW font{};
        GetObjectW(reinterpret_cast<HFONT>(SendMessageW(window, WM_GETFONT, 0, 0)), sizeof font, &font);
        font.lfWeight = FW_SEMIBOLD;
        font.lfHeight = MulDiv(font.lfHeight, 14, 10);
        state->heading = CreateFontIndirectW(&font);
        if (state->smokeTest) {
            const bool ready = state->heading && GetDlgItem(window, IDC_MONITOR) &&
                               GetDlgItem(window, IDC_RECORD) && GetDlgItem(window, IDC_NORMAL);
            EndDialog(window, ready ? 0 : 1);
            return TRUE;
        }
    }
    if (!state) {
        return FALSE;
    }

    int action = 0;
    switch (message) {
    case WM_CTLCOLORDLG:
        return reinterpret_cast<INT_PTR>(GetStockObject(WHITE_BRUSH));
    case WM_CTLCOLORSTATIC: {
        const auto dc = reinterpret_cast<HDC>(wParam);
        SetTextColor(dc, reinterpret_cast<HWND>(lParam) == GetDlgItem(window, IDC_STATUS) ? muted : ink);
        SetBkColor(dc, RGB(255, 255, 255));
        return reinterpret_cast<INT_PTR>(GetStockObject(WHITE_BRUSH));
    }
    case WM_DRAWITEM:
        if (wParam != IDC_RECORD && wParam != IDC_NORMAL) {
            return FALSE;
        }
        drawCard(*reinterpret_cast<DRAWITEMSTRUCT*>(lParam), *state);
        return TRUE;
    case WM_CLOSE:
        EndDialog(window, 0);
        return TRUE;
    case WM_DISPLAYCHANGE:
        PostMessageW(window, WM_APP, 0, 0);
        return TRUE;
    case WM_APP:
    case WM_INITDIALOG:
        break;
    case WM_COMMAND:
        action = LOWORD(wParam);
        if (action == IDOK) {
            action = GetDlgCtrlID(GetFocus());
            if (action != IDC_RECORD && action != IDC_NORMAL && action != IDC_REFRESH) {
                return TRUE;
            }
        }
        if (action == IDCANCEL) {
            EndDialog(window, 0);
            return TRUE;
        }
        if (action == IDC_MONITOR) {
            if (HIWORD(wParam) != CBN_SELCHANGE) {
                return FALSE;
            }
        } else if (action != IDC_RECORD && action != IDC_NORMAL && action != IDC_REFRESH) {
            return FALSE;
        }
        break;
    default:
        return FALSE;
    }
    status.str(L"");
    try {
        if (action == IDC_RECORD || action == IDC_NORMAL || action == IDC_MONITOR) {
            selectMode(window, *state, action);
        } else {
            refresh(window, *state);
        }
    } catch (const wchar_t* error) {
        status.str(L"");
        status << error;
    }
    SetDlgItemTextW(window, IDC_STATUS, status.str().c_str());
    return TRUE;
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
    const auto result = DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_MAIN),
                                        nullptr, dialogProc, reinterpret_cast<LPARAM>(&state));
    if (state.heading) {
        DeleteObject(state.heading);
    }
    if (instance) {
        CloseHandle(instance);
    }
    return result == 0 ? 0 : 1;
}
