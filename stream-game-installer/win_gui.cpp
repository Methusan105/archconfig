// A native window with the launcher's look: the same palette, the same cards, no
// browser. Plain Win32 - a window, an ownerdraw list, buttons, an edit for the log -
// so it runs on any Windows without WebView2 or a working local web server.
#ifndef _WIN32
int win_gui_unused();
int win_gui_unused() { return 0; }
#else

#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <commctrl.h>
#include <shlobj.h>
#include <shellapi.h>

#include <string>
#include <vector>

namespace gui {

// Palette lifted from the page's CSS.
constexpr COLORREF kBg = RGB(0x0f, 0x11, 0x15);
constexpr COLORREF kPanel = RGB(0x17, 0x1a, 0x21);
constexpr COLORREF kPanel2 = RGB(0x1e, 0x22, 0x2b);
constexpr COLORREF kLine = RGB(0x26, 0x2b, 0x36);
constexpr COLORREF kText = RGB(0xe7, 0xec, 0xf3);
constexpr COLORREF kDim = RGB(0x93, 0xa0, 0xb4);
constexpr COLORREF kAccent = RGB(0x4c, 0xc2, 0xff);

struct Game {
    std::wstring title;
    std::wstring tag;
    std::wstring meta;
    std::wstring manifest;
};

struct State {
    HWND window = nullptr;
    HWND games = nullptr;
    HWND search = nullptr;
    HWND folder = nullptr;
    HWND log = nullptr;
    HWND status = nullptr;
    HWND pack_folder = nullptr;
    HWND pack_out = nullptr;
    HWND pack_size = nullptr;
    HFONT normal = nullptr;
    HFONT bold = nullptr;
    std::vector<Game> items;
    int selected = -1;

    // Set by the client: fill the list, start an install, start a pack.
    void (*load)(State&) = nullptr;
    void (*install)(State&, const Game&, const std::wstring&) = nullptr;
    void (*pack_folder_into)(State&, const std::wstring&, const std::wstring&, int) = nullptr;
};

std::wstring wide(const std::string& text) {
    if (text.empty()) return L"";
    const int size = MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, nullptr, 0);
    std::wstring out(static_cast<size_t>(size > 0 ? size - 1 : 0), L'\0');
    if (size > 0) MultiByteToWideChar(CP_UTF8, 0, text.c_str(), -1, out.data(), size);
    return out;
}

std::string narrow(const std::wstring& text) {
    if (text.empty()) return "";
    const int size = WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(size > 0 ? size - 1 : 0), '\0');
    if (size > 0) WideCharToMultiByte(CP_UTF8, 0, text.c_str(), -1, out.data(), size, nullptr, nullptr);
    return out;
}

void log_line(State& state, const std::wstring& line) {
    const int length = GetWindowTextLengthW(state.log);
    std::wstring text(length, L'\0');
    if (length > 0) GetWindowTextW(state.log, text.data(), length + 1);
    text += line + L"\r\n";
    SetWindowTextW(state.log, text.c_str());
    SendMessageW(state.log, EM_SETSEL, static_cast<WPARAM>(text.size()), static_cast<LPARAM>(text.size()));
    SendMessageW(state.log, EM_SCROLLCARET, 0, 0);
}

std::wstring choose_folder(HWND owner) {
    wchar_t path[MAX_PATH] = {};
    BROWSEINFOW browse {};
    browse.hwndOwner = owner;
    browse.lpszTitle = L"Choose a folder";
    browse.ulFlags = BIF_RETURNONLYFSDIRS | BIF_NEWDIALOGSTYLE;
    LPITEMIDLIST item = SHBrowseForFolderW(&browse);
    if (item == nullptr) return L"";
    SHGetPathFromIDListW(item, path);
    CoTaskMemFree(item);
    return path;
}

void layout(State& state) {
    RECT client {};
    GetClientRect(state.window, &client);
    const int width = client.right;
    const int height = client.bottom;
    const int pad = 16;
    const int side = 340;
    const int left = width - side - pad * 2;

    MoveWindow(state.search, pad, 62, left - pad, 30, TRUE);
    MoveWindow(state.games, pad, 100, left - pad, height - 100 - 200, TRUE);
    MoveWindow(state.folder, width - side - pad, 108, side - 90, 26, TRUE);
    MoveWindow(state.status, width - side - pad, 190, side, 40, TRUE);
    MoveWindow(state.log, pad, height - 190, left - pad, 174, TRUE);
    MoveWindow(state.pack_folder, pad, height - 190 + 0, 10, 10, TRUE);
}

void paint_background(State& state, HDC dc) {
    RECT client {};
    GetClientRect(state.window, &client);
    HBRUSH back = CreateSolidBrush(kBg);
    FillRect(dc, &client, back);
    DeleteObject(back);

    auto panel = [&](int left, int top, int right, int bottom) {
        HBRUSH brush = CreateSolidBrush(kPanel);
        HPEN pen = CreatePen(PS_SOLID, 1, kLine);
        HGDIOBJ old_brush = SelectObject(dc, brush);
        HGDIOBJ old_pen = SelectObject(dc, pen);
        RoundRect(dc, left, top, right, bottom, 12, 12);
        SelectObject(dc, old_brush);
        SelectObject(dc, old_pen);
        DeleteObject(brush);
        DeleteObject(pen);
    };

    RECT client2 {};
    GetClientRect(state.window, &client2);
    panel(8, 96, client2.right - 356, client2.bottom - 200);
    panel(client2.right - 348, 96, client2.right - 8, client2.bottom - 200);
}

void draw_text(HDC dc, State& state, int x, int y, const wchar_t* text, COLORREF colour, bool bold) {
    SetBkMode(dc, TRANSPARENT);
    SetTextColor(dc, colour);
    HGDIOBJ old = SelectObject(dc, bold ? state.bold : state.normal);
    TextOutW(dc, x, y, text, static_cast<int>(wcslen(text)));
    SelectObject(dc, old);
}

LRESULT CALLBACK window_proc(HWND window, UINT message, WPARAM wparam, LPARAM lparam) {
    State* state = reinterpret_cast<State*>(GetWindowLongPtrW(window, GWLP_USERDATA));

    switch (message) {
        case WM_CREATE: {
            auto* created = static_cast<State*>(reinterpret_cast<CREATESTRUCTW*>(lparam)->lpCreateParams);
            SetWindowLongPtrW(window, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(created));
            created->window = window;

            created->normal = CreateFontW(-15, 0, 0, 0, FW_NORMAL, FALSE, FALSE, FALSE,
                                          DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                          CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");
            created->bold = CreateFontW(-16, 0, 0, 0, FW_SEMIBOLD, FALSE, FALSE, FALSE,
                                        DEFAULT_CHARSET, OUT_DEFAULT_PRECIS, CLIP_DEFAULT_PRECIS,
                                        CLEARTYPE_QUALITY, DEFAULT_PITCH, L"Segoe UI");

            created->search = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL,
                                              0, 0, 0, 0, window, reinterpret_cast<HMENU>(100),
                                              nullptr, nullptr);
            SendMessageW(created->search, EM_SETCUEBANNER, TRUE,
                         reinterpret_cast<LPARAM>(L"Search releases…"));

            created->games = CreateWindowExW(0, WC_LISTVIEWW, L"",
                                             WS_CHILD | WS_VISIBLE | LVS_REPORT | LVS_SINGLESEL |
                                                 LVS_OWNERDRAWFIXED | LVS_NOCOLUMNHEADER,
                                             0, 0, 0, 0, window, reinterpret_cast<HMENU>(101),
                                             nullptr, nullptr);
            ListView_SetExtendedListViewStyle(created->games, LVS_EX_FULLROWSELECT | LVS_EX_DOUBLEBUFFER);
            LVCOLUMNW column {};
            column.mask = LVCF_WIDTH;
            column.cx = 600;
            ListView_InsertColumn(created->games, 0, &column);

            created->folder = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | ES_AUTOHSCROLL,
                                              0, 0, 0, 0, window, reinterpret_cast<HMENU>(102),
                                              nullptr, nullptr);

            CreateWindowExW(0, L"BUTTON", L"Browse", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                            0, 0, 0, 0, window, reinterpret_cast<HMENU>(103), nullptr, nullptr);
            CreateWindowExW(0, L"BUTTON", L"Install", WS_CHILD | WS_VISIBLE | BS_DEFPUSHBUTTON,
                            0, 0, 0, 0, window, reinterpret_cast<HMENU>(104), nullptr, nullptr);
            CreateWindowExW(0, L"BUTTON", L"Stop", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                            0, 0, 0, 0, window, reinterpret_cast<HMENU>(105), nullptr, nullptr);
            CreateWindowExW(0, L"BUTTON", L"Refresh", WS_CHILD | WS_VISIBLE | BS_PUSHBUTTON,
                            1050, 16, 94, 28, window, reinterpret_cast<HMENU>(106), nullptr,
                            nullptr);

            created->status = CreateWindowExW(0, L"STATIC", L"", WS_CHILD | WS_VISIBLE,
                                              0, 0, 0, 0, window, reinterpret_cast<HMENU>(107),
                                              nullptr, nullptr);
            created->log = CreateWindowExW(0, L"EDIT", L"",
                                           WS_CHILD | WS_VISIBLE | ES_MULTILINE | ES_READONLY |
                                               WS_VSCROLL,
                                           0, 0, 0, 0, window, reinterpret_cast<HMENU>(108),
                                           nullptr, nullptr);

            HFONT font = created->normal;
            for (int id = 100; id <= 108; ++id) {
                if (HWND control = GetDlgItem(window, id)) SendMessageW(control, WM_SETFONT,
                                                                       reinterpret_cast<WPARAM>(font),
                                                                       TRUE);
            }
            if (created->load != nullptr) created->load(*created);
            return 0;
        }
        case WM_SIZE:
            if (state != nullptr) layout(*state);
            return 0;
        case WM_ERASEBKGND:
            if (state != nullptr) paint_background(*state, reinterpret_cast<HDC>(wparam));
            return 1;
        case WM_PAINT: {
            PAINTSTRUCT paint {};
            HDC dc = BeginPaint(window, &paint);
            if (state != nullptr) {
                paint_background(*state, dc);
                draw_text(dc, *state, 16, 16, L"Stream Game Installer", kText, true);
                draw_text(dc, *state, 190, 20, L"Games-and-Programs", kDim, false);
            }
            EndPaint(window, &paint);
            return 0;
        }
        case WM_DRAWITEM: {
            auto* item = reinterpret_cast<DRAWITEMSTRUCT*>(lparam);
            if (state == nullptr || item->hwndItem != state->games) break;
            const int index = static_cast<int>(item->itemID);
            if (index < 0 || index >= static_cast<int>(state->items.size())) return 0;
            const Game& game = state->items[static_cast<size_t>(index)];
            const bool selected = (index == state->selected);

            HBRUSH back = CreateSolidBrush(selected ? kPanel2 : kPanel);
            FillRect(item->hDC, &item->rcItem, back);
            DeleteObject(back);

            const int top = item->rcItem.top + 8;
            draw_text(item->hDC, *state, item->rcItem.left + 14, top, game.title.c_str(), kText, true);
            draw_text(item->hDC, *state, item->rcItem.left + 14, top + 20, game.meta.c_str(), kDim,
                      false);
            draw_text(item->hDC, *state, item->rcItem.right - 150, top, game.tag.c_str(), kAccent,
                      false);
            return 1;
        }
        case WM_NOTIFY: {
            auto* header = reinterpret_cast<NMHDR*>(lparam);
            if (state != nullptr && header->idFrom == 101 && header->code == LVN_ITEMCHANGED) {
                auto* changed = reinterpret_cast<NMLISTVIEW*>(lparam);
                if (changed->uNewState & LVIS_SELECTED) state->selected = changed->iItem;
            }
            return 0;
        }
        case WM_COMMAND: {
            if (state == nullptr) break;
            const int id = LOWORD(wparam);
            if (id == 103) {
                const std::wstring path = choose_folder(window);
                if (!path.empty()) SetWindowTextW(state->folder, path.c_str());
            } else if (id == 104) {
                if (state->selected >= 0 && state->selected < static_cast<int>(state->items.size()) &&
                    state->install != nullptr) {
                    wchar_t buffer[MAX_PATH] = {};
                    GetWindowTextW(state->folder, buffer, MAX_PATH);
                    state->install(*state, state->items[static_cast<size_t>(state->selected)],
                                   buffer);
                }
            } else if (id == 105) {
                log_line(*state, L"  stopping…");
            } else if (id == 106) {
                if (state->load != nullptr) state->load(*state);
            }
            return 0;
        }
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        default:
            break;
    }
    return DefWindowProcW(window, message, wparam, lparam);
}

int run(State& state) {
    SetProcessDPIAware();
    INITCOMMONCONTROLSEX controls {};
    controls.dwSize = sizeof controls;
    controls.dwICC = ICC_LISTVIEW_CLASSES;
    InitCommonControlsEx(&controls);

    WNDCLASSW window_class {};
    window_class.lpfnWndProc = window_proc;
    window_class.hInstance = GetModuleHandleW(nullptr);
    window_class.lpszClassName = L"StreamGameInstaller";
    window_class.hCursor = LoadCursorA(nullptr, IDC_ARROW);
    window_class.hbrBackground = CreateSolidBrush(kBg);
    RegisterClassW(&window_class);

    HWND window = CreateWindowExW(0, L"StreamGameInstaller", L"Stream Game Installer",
                                  WS_OVERLAPPEDWINDOW, CW_USEDEFAULT, CW_USEDEFAULT, 1180, 760,
                                  nullptr, nullptr, GetModuleHandleW(nullptr), &state);
    if (window == nullptr) return 1;
    ShowWindow(window, SW_SHOW);
    UpdateWindow(window);

    MSG message {};
    while (GetMessageW(&message, nullptr, 0, 0)) {
        TranslateMessage(&message);
        DispatchMessageW(&message);
    }
    return 0;
}

}  // namespace gui

#endif  // _WIN32
