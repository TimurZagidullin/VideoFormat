// Dialogs and input for the selected display.
void updateWindow(HWND window, WindowState& state);

void unregisterKeys(HWND window) {
    UnregisterHotKey(window, 1);
    UnregisterHotKey(window, 2);
}

bool registerKeys(HWND window, const Bindings& bindings) {
    unregisterKeys(window);
    for (int i = 0; i < 2; ++i) {
        const auto chord = bindings[i].chord;
        if (!chord) continue;
        const BYTE flags = HIBYTE(chord);
        UINT mods = MOD_NOREPEAT;
        if (flags & HOTKEYF_CONTROL) mods |= MOD_CONTROL;
        if (flags & HOTKEYF_ALT) mods |= MOD_ALT;
        if (flags & HOTKEYF_SHIFT) mods |= MOD_SHIFT;
        if (!(mods & (MOD_CONTROL | MOD_ALT)) ||
            !RegisterHotKey(window, i + 1, mods, LOBYTE(chord))) {
            unregisterKeys(window);
            return false;
        }
    }
    return true;
}

void syncBindings(HWND window, WindowState& state) {
    const std::wstring path = state.selected ? state.selected->path : L"";
    if (path == state.boundDisplay || state.smokeTest) return;
    state.boundDisplay = path;
    state.bindings = {};
    unregisterKeys(window);
    if (path.empty()) return;
    DWORD length = sizeof(Bindings);
    const auto key = L"Keys:" + path;
    Bindings saved{};
    if (RegGetValueW(HKEY_CURRENT_USER, settingsKey, key.c_str(), RRF_RT_REG_BINARY,
                     nullptr, &saved, &length) == ERROR_SUCCESS && length == sizeof saved) {
        state.bindings = saved;
        if (!registerKeys(window, saved)) {
            MessageBoxW(window, L"Горячие клавиши заняты. Измените сочетания в настройках.",
                        L"VideoFormat", MB_ICONWARNING);
        }
    }
}

struct KeyDialog {
    std::wstring path;
    std::vector<Resolution> modes;
    Bindings bindings;
};

INT_PTR CALLBACK keysProc(HWND dialog, UINT message, WPARAM wParam, LPARAM lParam) {
    auto* config = reinterpret_cast<KeyDialog*>(GetWindowLongPtrW(dialog, DWLP_USER));
    if (message == WM_INITDIALOG) {
        config = reinterpret_cast<KeyDialog*>(lParam);
        SetWindowLongPtrW(dialog, DWLP_USER, lParam);
        for (int i = 0; i < 2; ++i) {
            HWND combo = GetDlgItem(dialog, IDC_MODE1 + i);
            int choice = -1;
            for (size_t j = 0; j < config->modes.size(); ++j) {
                const auto size = config->modes[j];
                SendMessageW(combo, CB_ADDSTRING, 0, reinterpret_cast<LPARAM>(label(size).c_str()));
                if (size == config->bindings[i].size) choice = static_cast<int>(j);
            }
            SendMessageW(combo, CB_SETCURSEL, choice, 0);
            SendDlgItemMessageW(dialog, IDC_KEY1 + i, HKM_SETHOTKEY, config->bindings[i].chord, 0);
        }
        return TRUE;
    }
    if (message != WM_COMMAND) return FALSE;
    switch (LOWORD(wParam)) {
    case IDC_CLEAR:
        for (int i = 0; i < 2; ++i) SendDlgItemMessageW(dialog, IDC_KEY1 + i, HKM_SETHOTKEY, 0, 0);
        return TRUE;
    case IDCANCEL:
        EndDialog(dialog, IDCANCEL);
        return TRUE;
    case IDOK:
        break;
    default:
        return FALSE;
    }
    Bindings next{};
    for (int i = 0; i < 2; ++i) {
        const auto index = SendDlgItemMessageW(dialog, IDC_MODE1 + i, CB_GETCURSEL, 0, 0);
        const auto chord = static_cast<WORD>(SendDlgItemMessageW(dialog, IDC_KEY1 + i, HKM_GETHOTKEY, 0, 0));
        if (chord && (index < 0 || !LOBYTE(chord) || !(HIBYTE(chord) & (HOTKEYF_CONTROL | HOTKEYF_ALT)))) {
            MessageBoxW(dialog, L"Выберите разрешение и сочетание с Ctrl или Alt.", L"VideoFormat", MB_ICONWARNING);
            return TRUE;
        }
        if (index >= 0) next[i] = {config->modes[index], chord, 0};
    }
    if (next[0].chord && next[1].chord &&
        (next[0].chord == next[1].chord || next[0].size == next[1].size)) {
        MessageBoxW(dialog, L"Выберите разные режимы и сочетания.", L"VideoFormat", MB_ICONWARNING);
        return TRUE;
    }
    HWND parent = GetParent(dialog);
    auto& state = *reinterpret_cast<WindowState*>(GetWindowLongPtrW(parent, DWLP_USER));
    if (config->path != state.boundDisplay) {
        MessageBoxW(dialog, L"Выбранный монитор отключён.", L"VideoFormat", MB_ICONWARNING);
        EndDialog(dialog, IDCANCEL);
        return TRUE;
    }
    const auto key = L"Keys:" + config->path;
    const bool registered = registerKeys(parent, next);
    if (!registered || RegSetKeyValueW(HKEY_CURRENT_USER, settingsKey, key.c_str(), REG_BINARY,
                                        &next, sizeof next) != ERROR_SUCCESS) {
        registerKeys(parent, state.bindings);
        MessageBoxW(dialog, registered ? L"Не удалось сохранить сочетания." : L"Сочетание занято. Выберите другое.",
                    L"VideoFormat", MB_ICONWARNING);
        return TRUE;
    }
    state.bindings = next;
    EndDialog(dialog, IDOK);
    return TRUE;
}

void editBindings(HWND window, WindowState& state) {
    KeyDialog config{state.selected->path, state.resolutions, state.bindings};
    for (int i = 0; i < 2; ++i) {
        if (!config.bindings[i].size.width) {
            const Resolution preferred{i ? normalWidth : recordingWidth, height};
            if (state.rates.contains(preferred)) config.bindings[i].size = preferred;
            else if (config.modes.size() > static_cast<size_t>(i)) config.bindings[i].size = config.modes[i];
        }
    }
    state.editing = true;
    unregisterKeys(window);
    const auto result = DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_KEYS),
                                        window, keysProc, reinterpret_cast<LPARAM>(&config));
    state.editing = false;
    if (result != IDOK && !registerKeys(window, state.bindings)) {
        throw L"Не удалось восстановить горячие клавиши. Проверьте настройки.";
    }
    if (result == -1) throw L"Не удалось открыть настройки.";
}

INT_PTR CALLBACK renameProc(HWND dialog, UINT message, WPARAM wParam, LPARAM lParam) {
    if (message == WM_INITDIALOG) {
        SetWindowLongPtrW(dialog, DWLP_USER, lParam);
        SendDlgItemMessageW(dialog, IDC_NAME, EM_SETLIMITTEXT, 48, 0);
        SetDlgItemTextW(dialog, IDC_NAME, reinterpret_cast<std::wstring*>(lParam)->c_str());
        return TRUE;
    }
    if (message != WM_COMMAND) return FALSE;
    if (LOWORD(wParam) == IDOK) {
        wchar_t value[49]{};
        GetDlgItemTextW(dialog, IDC_NAME, value, 49);
        *reinterpret_cast<std::wstring*>(GetWindowLongPtrW(dialog, DWLP_USER)) = value;
    } else if (LOWORD(wParam) != IDCANCEL) {
        return FALSE;
    }
    EndDialog(dialog, LOWORD(wParam));
    return TRUE;
}

enum class Action { Apply, Rename, Pin };

void performAction(HWND window, WindowState& state, Resolution size, Action action) {
    if (!state.selected || state.editing) return;
    try {
        if (action == Action::Pin) {
            state.toggle(size);
        } else if (action == Action::Rename) {
            if (!state.favorites.contains(size)) return;
            auto name = state.aliases[size];
            const auto key = aliasKey(*state.selected, size);
            state.editing = true;
            const auto result = DialogBoxParamW(GetModuleHandleW(nullptr), MAKEINTRESOURCEW(IDD_RENAME),
                                                window, renameProc, reinterpret_cast<LPARAM>(&name));
            state.editing = false;
            if (result != IDOK) return;
            if (RegSetKeyValueW(HKEY_CURRENT_USER, settingsKey, key.c_str(), REG_SZ, name.c_str(),
                                static_cast<DWORD>((name.size()+1) * sizeof(wchar_t))) != ERROR_SUCCESS) {
                throw L"Не удалось сохранить название.";
            }
            refresh(state);
        } else {
            applyResolution(window, state, size);
            refresh(state);
        }
    } catch (const wchar_t* message) {
        MessageBoxW(window, message, L"VideoFormat", MB_ICONWARNING);
        refresh(state);
    }
    updateWindow(window, state);
}

LRESULT CALLBACK hoverProc(HWND button, UINT message, WPARAM wParam, LPARAM lParam, UINT_PTR, DWORD_PTR) {
    if (message == WM_MOUSEMOVE && !GetPropW(button, L"Hover")) {
        TRACKMOUSEEVENT tracking{sizeof tracking, TME_LEAVE, button, 0};
        TrackMouseEvent(&tracking);
        SetPropW(button, L"Hover", reinterpret_cast<HANDLE>(1));
        InvalidateRect(button, nullptr, FALSE);
    } else if (message == WM_MOUSELEAVE) {
        RemovePropW(button, L"Hover");
        InvalidateRect(button, nullptr, FALSE);
    }
    return DefSubclassProc(button, message, wParam, lParam);
}

int limit(const WindowState& state) {
    return std::max(0, static_cast<int>(state.visible.size()) - visibleRows) * state.rowHeight;
}

void updateScroll(HWND list, WindowState& state) {
    state.pressed = -1;
    state.offset = std::clamp(state.offset, 0, limit(state));
    state.target = std::clamp(state.target, 0, limit(state));
    SCROLLINFO info{sizeof info, SIF_PAGE | SIF_POS | SIF_RANGE, 0,
                    std::max(0, static_cast<int>(state.visible.size()) * state.rowHeight - 1),
                    static_cast<UINT>(visibleRows * state.rowHeight), state.offset, 0};
    SetScrollInfo(list, SB_VERT, &info, TRUE);
    InvalidateRect(list, nullptr, FALSE);
}

void drawDisplay(Graphics& g, float center, Resolution size) {
    const auto saved = g.Save();
    const float ratio = static_cast<float>(size.width) / size.height;
    const bool wide = ratio > 2;
    const float w = std::min(70.f, 34.f * ratio);
    const float h = w / ratio;
    const float left = 47 - w / 2;
    const float top = center + 12 - h;
    SolidBrush metal{Color(0xff818990)};
    rounded(g, {44,center+11,6,6},1,metal);
    rounded(g, {35,center+17,24,2},1,metal);
    SolidBrush frame{Color(0xff343941)};
    rounded(g, {left-1,top-1,w+2,h+2},4,frame);
    g.SetClip(RectF(left+1,top+1,w-2,h-2),CombineModeIntersect);
    g.TranslateTransform(left, top);
    g.ScaleTransform(w / 70.f, h / 30.f);
    LinearGradientBrush sky(PointF(0,0),PointF(0,22),Color(wide ? 0xff65adc8 : 0xffda86a3),
                            Color(wide ? 0xffe7f4ce : 0xffffce94));
    g.FillRectangle(&sky,0,0,70,30);
    SolidBrush sun{Color(0xfffff5cb)};
    g.FillEllipse(&sun,43,7,9,9);
    auto hills = [&](DWORD color, int start, int x1, int y1, int x2, int y2, int end) {
        SolidBrush brush{Color(color)};
        GraphicsPath path;
        path.AddBezier(0,start,x1,y1,x2,y2,70,end);
        path.AddLine(70,30,0,30);
        path.CloseFigure();
        g.FillPath(&brush,&path);
    };
    hills(wide ? 0xff73b3ac : 0xffe78a68,18,14,4,30,27,10);
    hills(wide ? 0xff357f87 : 0xffae5360,12,24,30,44,9,20);
    hills(wide ? 0xff145365 : 0xff5f3659,24,29,10,37,35,15);
    g.Restore(saved);
}

void paintList(HWND list, const WindowState& state) {
    PAINTSTRUCT paint{};
    HDC dc = BeginPaint(list, &paint);
    RECT client{};
    GetClientRect(list, &client);
    HDC memory = CreateCompatibleDC(dc);
    HBITMAP image = CreateCompatibleBitmap(dc, client.right, client.bottom);
    const auto previous = SelectObject(memory, image);
    {
        Graphics g(memory);
        const auto c = colors(state.dark);
        g.Clear(Color(c.background));
        g.SetSmoothingMode(SmoothingModeAntiAlias);
        g.SetTextRenderingHint(TextRenderingHintClearTypeGridFit);
        const float scale = state.rowHeight / 84.f;
        g.ScaleTransform(scale, scale);
        const float w = client.right / scale;
        for (int i = state.offset / state.rowHeight; i < static_cast<int>(state.visible.size()); ++i) {
            const float top = (i * state.rowHeight - state.offset) / scale;
            if (top >= client.bottom / scale) break;
            const auto size = state.visible[i];
            const bool active = state.current && dimensions(*state.current) == size;
            const bool pinned = state.favorites.contains(size);
            const bool hovered = state.hover == i;
            const DWORD fill = active ? (hovered ? (state.dark ? 0xff304c42 : 0xffd5f1e7) : c.tint)
                                      : (hovered ? c.surface : c.background);
            SolidBrush surface{Color(fill)};
            rounded(g, {0,top,w,80}, 13, surface);
            const float y = top + 40;
            drawDisplay(g,y,size);
            const auto alias = state.aliases.find(size);
            const bool named = pinned && alias != state.aliases.end() && !alias->second.empty();
            const auto rate = state.rates.find(size);
            const DWORD hz = rate == state.rates.end() ? 0 : rate->second;
            const std::wstring frequency = hz > 1 ? std::to_wstring(hz) + L" Гц" : L"Авто";
            const float check = w - (state.all ? 98.f : 29.f);
            drawText(g, named ? alias->second : label(size), {96,top+12,check-115,30}, 17,c.ink,true);
            drawText(g, named ? label(size) + L"  ·  " + frequency : frequency,
                     {96,top+39,check-115,27},14,c.muted);
            if (active) {
                SolidBrush selected{Color(c.accent)};
                g.FillEllipse(&selected,check-10,y-10,20.f,20.f);
                Pen tick(Color(c.background),2.f);
                g.DrawLine(&tick,check-5,y,check-1,y+4);
                g.DrawLine(&tick,check-1,y+4,check+5,y-4);
            } else {
                Pen circle(Color(state.dark ? 0xff484c52 : 0xffd4d8dd),1.2f);
                g.DrawEllipse(&circle,check-9,y-9,18.f,18.f);
            }
            if (state.all) {
                if (pinned) {
                    Pen pencil(Color(c.muted), 2.8f);
                    g.DrawLine(&pencil,w-65,y+5,w-55,y-5);
                    g.DrawLine(&pencil,w-53,y-7,w-52,y-8);
                }
                drawStar(g,w-21,y,10,pinned ? c.accent : c.muted,pinned);
            }
            if (GetFocus() == list && state.focus == i) {
                Pen focus(Color(c.accent), 1.f);
                focus.SetDashStyle(DashStyleDot);
                g.DrawRectangle(&focus,3.f,top+3,w-6,74.f);
            }
        }
    }
    BitBlt(dc,0,0,client.right,client.bottom,memory,0,0,SRCCOPY);
    SelectObject(memory, previous);
    DeleteObject(image);
    DeleteDC(memory);
    EndPaint(list, &paint);
}

LRESULT CALLBACK listProc(HWND list, UINT message, WPARAM wParam, LPARAM lParam, UINT_PTR, DWORD_PTR data) {
    auto& state = *reinterpret_cast<WindowState*>(data);
    const int count = static_cast<int>(state.visible.size());
    const int row = state.rowHeight;
    switch (message) {
    case WM_ERASEBKGND:
        return 1;
    case WM_PAINT:
        paintList(list, state);
        return 0;
    case WM_GETDLGCODE:
        return DLGC_WANTARROWS | DLGC_WANTCHARS;
    case WM_SETFOCUS:
    case WM_KILLFOCUS:
        InvalidateRect(list, nullptr, FALSE);
        break;
    case WM_KEYDOWN:
        if (!count) return 0;
        if (wParam == VK_UP || wParam == VK_DOWN) {
            state.focus = std::clamp(state.focus + (wParam == VK_UP ? -1 : 1), 0, count - 1);
            state.target = std::clamp(state.target, (state.focus + 1 - visibleRows) * row, state.focus * row);
            SetTimer(list, 1, 16, nullptr);
        } else if (wParam == VK_SPACE || wParam == VK_F2 || wParam == VK_RETURN) {
            const auto action = wParam == VK_SPACE ? Action::Pin : wParam == VK_F2 ? Action::Rename : Action::Apply;
            performAction(GetParent(list), state, state.visible[state.focus], action);
        }
        return 0;
    case WM_MOUSEWHEEL:
        state.target = std::clamp(state.target - MulDiv(GET_WHEEL_DELTA_WPARAM(wParam), row, WHEEL_DELTA),
                                  0, limit(state));
        state.hover = -1;
        if (state.target != state.offset) SetTimer(list, 1, 16, nullptr);
        return 0;
    case WM_VSCROLL: {
        const auto code = LOWORD(wParam);
        if (code == SB_THUMBTRACK || code == SB_THUMBPOSITION) {
            SCROLLINFO info{};
            info.cbSize = sizeof info;
            info.fMask = SIF_TRACKPOS;
            GetScrollInfo(list, SB_VERT, &info);
            state.offset = state.target = info.nTrackPos;
            updateScroll(list,state);
        } else {
            if (code == SB_LINEUP || code == SB_PAGEUP) state.target -= row;
            if (code == SB_LINEDOWN || code == SB_PAGEDOWN) state.target += row;
            state.target = std::clamp(state.target, 0, limit(state));
            SetTimer(list, 1, 16, nullptr);
        }
        return 0;
    }
    case WM_TIMER: {
        const int distance = state.target - state.offset;
        state.offset += std::abs(distance) <= 3 ? distance : distance / 3;
        if (state.offset == state.target) KillTimer(list, 1);
        SetScrollPos(list, SB_VERT, state.offset, TRUE);
        InvalidateRect(list, nullptr, FALSE);
        return 0;
    }
    case WM_MOUSELEAVE:
        state.hover = state.pressed = -1;
        InvalidateRect(list, nullptr, FALSE);
        return 0;
    case WM_MOUSEMOVE:
    case WM_LBUTTONDOWN:
    case WM_LBUTTONUP: {
        const int pixel = GET_Y_LPARAM(lParam) + state.offset;
        const int index = pixel / row;
        if (message == WM_MOUSEMOVE) {
            TRACKMOUSEEVENT tracking{sizeof tracking, TME_LEAVE, list, 0};
            TrackMouseEvent(&tracking);
            const int hover = pixel % row < row * 80 / 84 ? index : -1;
            if (state.hover != hover) {
                state.hover = hover;
                InvalidateRect(list, nullptr, FALSE);
            }
            return 0;
        }
        if (index < 0 || index >= count || pixel % row >= row * 80 / 84) return 0;
        RECT rect{};
        GetClientRect(list, &rect);
        const int right = MulDiv(rect.right - GET_X_LPARAM(lParam), 84, row);
        int zone = 0;
        if (state.all && right < 41) zone = 2;
        else if (state.all && right < 82 && state.favorites.contains(state.visible[index])) zone = 1;
        if (message == WM_LBUTTONDOWN) {
            KillTimer(list, 1);
            state.target = state.offset;
            SetFocus(list);
            state.focus = index;
            state.pressed = index * 3 + zone;
        } else if (state.pressed == index * 3 + zone) {
            state.pressed = -1;
            const Action action = zone == 2 ? Action::Pin : zone == 1 ? Action::Rename : Action::Apply;
            performAction(GetParent(list), state, state.visible[index], action);
        }
        return 0;
    }
    }
    return DefSubclassProc(list, message, wParam, lParam);
}
