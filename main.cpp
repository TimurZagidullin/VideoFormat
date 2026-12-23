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

std::wostringstream console;

constexpr char version[] = "0.2.2";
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
    console << mode.dmPelsWidth << L"×" << mode.dmPelsHeight
               << L", " << mode.dmDisplayFrequency << L" Гц";
}

bool readChoice(std::wstring& choice) {
    console << L"> ";
    const auto output = console.str();
    console.str(L"");
    DWORD count = 0;
    if (!WriteConsoleW(GetStdHandle(STD_OUTPUT_HANDLE), output.data(),
                       static_cast<DWORD>(output.size()), &count, nullptr)) {
        return false;
    }

    wchar_t buffer[64];
    choice.clear();
    const HANDLE input = GetStdHandle(STD_INPUT_HANDLE);
    while (ReadConsoleW(input, buffer, static_cast<DWORD>(std::size(buffer)), &count, nullptr) && count) {
        choice.append(buffer, count);
        const auto newline = choice.find_first_of(L"\r\n");
        if (newline != std::wstring::npos) {
            choice.resize(newline);
            return true;
        }
    }
    return false;
}

void chooseMonitor(const std::vector<Monitor>& monitors, Settings& settings) {
    if (monitors.empty()) {
        console << L"Внешний монитор недоступен. Подключите его и включите "
                      L"«Расширить» или «Только второй экран» в меню Win+P.\n";
        return;
    }

    for (size_t i = 0; i < monitors.size(); ++i) {
        console << i + 1 << L". " << monitors[i].name << L" (" << monitors[i].source << L")";
        if (const auto mode = readMode(monitors[i], ENUM_CURRENT_SETTINGS)) {
            console << L" — ";
            showMode(*mode);
        }
        console << L"\n";
    }
    console << L"Введите номер внешнего монитора или 0 для отмены.\n";

    std::wstring choice;
    if (!readChoice(choice) || choice == L"0") {
        return;
    }
    for (size_t i = 0; i < monitors.size(); ++i) {
        if (choice == std::to_wstring(i + 1)) {
            Settings selected{};
            if (_wcsicmp(monitors[i].path.c_str(), settings.monitorPath) == 0) {
                return;
            }
            wcscpy_s(selected.monitorPath, std::size(selected.monitorPath), monitors[i].path.c_str());
            saveSettings(selected);
            settings = selected;
            return;
        }
    }
    console << L"В списке нет такого номера.\n";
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
        console << L"Этот режим уже включён.\n";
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
        console << L"Windows отклонила проверку режима. Код " << test << L".\n";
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
        console << L"Windows не применила режим сразу. Код " << applied << L".\n";
        return;
    }

    const auto actual = readMode(monitor, ENUM_CURRENT_SETTINGS);
    if (!actual) {
        throw L"Windows приняла изменение, но прочитать текущий режим не удалось.";
    }
    console << L"Текущий режим — ";
    showMode(*actual);
    console << L".\n";
    if (actual->dmPelsWidth != width || actual->dmPelsHeight != height) {
        console << L"Разрешение отличается от выбранного.\n";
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
        console << L"Не удалось настроить ярлык на рабочем столе. Код 0x"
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

} // namespace

int main(int argc, char* argv[]) {
    if (argc == 2 && std::string_view(argv[1]) == "--version") {
        std::cout << "VideoFormat " << version << '\n';
        return 0;
    }

    if (argc == 2 && std::string_view(argv[1]) == "--check-icon") {
        return checkIconResource();
    }

    DWORD inputMode = 0;
    if (!GetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), &inputMode) ||
        !SetConsoleMode(GetStdHandle(STD_INPUT_HANDLE), inputMode | ENABLE_LINE_INPUT | ENABLE_ECHO_INPUT)) {
        std::cerr << "Open VideoFormat in a Windows console.\n";
        return 1;
    }
    SetConsoleTitleW(L"VideoFormat");

    const HANDLE instance = CreateMutexW(nullptr, TRUE, L"Local\\VideoFormat");
    const DWORD mutexStatus = GetLastError();
    if (!instance || mutexStatus == ERROR_ALREADY_EXISTS) {
        if (instance) {
            CloseHandle(instance);
        }
        console << L"Закройте другое окно VideoFormat и попробуйте снова.\n";
        std::wstring choice;
        readChoice(choice);
        return 1;
    }

    Settings settings = loadSettings();
    console << L"VideoFormat " << version << L"\n";
    ensureDesktopShortcut();
    for (;;) {
        try {
            auto monitors = activeMonitors();
            const auto selected = std::find_if(monitors.begin(), monitors.end(), [&](const auto& monitor) {
                return _wcsicmp(monitor.path.c_str(), settings.monitorPath) == 0;
            });
            if (selected != monitors.end()) {
                console << L"\nМонитор — " << selected->name;
                if (const auto mode = readMode(*selected, ENUM_CURRENT_SETTINGS)) {
                    console << L", ";
                    showMode(*mode);
                }
                console << L"\n1. Для записи — 1920×1080\n2. Обычный режим — 2560×1080\n";
            } else {
                console << L"\nВыберите внешний монитор через пункт 3.\n";
            }
            console << L"3. Выбрать внешний монитор\n0. Выход\n";

            std::wstring choice;
            if (!readChoice(choice) || choice == L"0") {
                break;
            }
            if (choice == L"3") {
                chooseMonitor(monitors, settings);
            } else if ((choice == L"1" || choice == L"2") && selected != monitors.end()) {
                // Resolve the physical monitor again after waiting for keyboard input.
                const auto current = activeMonitors();
                const auto connected = std::find_if(current.begin(), current.end(), [&](const auto& monitor) {
                    return _wcsicmp(monitor.path.c_str(), settings.monitorPath) == 0;
                });
                if (connected == current.end()) {
                    throw L"Выбранный монитор сейчас недоступен.";
                }
                switchMode(*connected, settings, choice == L"1" ? recordingWidth : normalWidth);
            } else {
                console << L"Введите номер пункта меню.\n";
            }
        } catch (const wchar_t* message) {
            console << L"\n" << message << L"\nНажмите Enter, чтобы вернуться в меню, или 0 для выхода.\n";
            std::wstring choice;
            if (!readChoice(choice) || choice == L"0") {
                break;
            }
        }
    }
    CloseHandle(instance);
}
