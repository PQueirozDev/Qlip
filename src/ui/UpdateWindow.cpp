#include "ui/UpdateWindow.h"

#include <uxtheme.h>

#include "ui/Theme.h"
#include "utils/Logger.h"

namespace {

constexpr wchar_t kWindowClass[] = L"QlipUpdateWindow";
constexpr UINT_PTR kIdUpdate = 3001;
constexpr UINT_PTR kIdLater = 3002;
constexpr UINT_PTR kIdSkip = 3003;

// Layout em pixels (como a janela de configurações).
constexpr int kClientWidth = 500;
constexpr int kClientHeight = 396;
constexpr RECT kNotesCard{24, 92, 476, 292};
constexpr RECT kProgressRect{24, 326, 476, 330};
constexpr RECT kSkipRect{24, 340, 172, 376};
constexpr RECT kLaterRect{252, 340, 352, 376};
constexpr RECT kUpdateRect{362, 340, 476, 376};

HWND makeStatic(HWND parent, HINSTANCE instance, const wchar_t* text, const RECT& rect) {
    return CreateWindowExW(0, L"STATIC", text, WS_CHILD | WS_VISIBLE | SS_NOPREFIX, rect.left, rect.top, rect.right - rect.left,
                           rect.bottom - rect.top, parent, nullptr, instance, nullptr);
}

HWND makeButton(HWND parent, HINSTANCE instance, const wchar_t* text, const RECT& rect, UINT_PTR id) {
    return CreateWindowExW(0, L"BUTTON", text, WS_CHILD | WS_VISIBLE | WS_TABSTOP | BS_OWNERDRAW, rect.left, rect.top,
                           rect.right - rect.left, rect.bottom - rect.top, parent, reinterpret_cast<HMENU>(id), instance, nullptr);
}

}  // namespace

UpdateWindow::UpdateWindow(HINSTANCE instance, Callbacks callbacks) : instance_(instance), callbacks_(std::move(callbacks)) {
    backgroundBrush_ = CreateSolidBrush(theme::kBackground);
    surfaceBrush_ = CreateSolidBrush(theme::kSurface);
}

UpdateWindow::~UpdateWindow() {
    if (hwnd_) DestroyWindow(hwnd_);
    for (HFONT font : {titleFont_, bodyFont_, labelFont_, buttonFont_}) {
        if (font) DeleteObject(font);
    }
    for (HBRUSH brush : {backgroundBrush_, surfaceBrush_}) {
        if (brush) DeleteObject(brush);
    }
}

bool UpdateWindow::create() {
    WNDCLASSEXW wc{};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = &UpdateWindow::wndProc;
    wc.hInstance = instance_;
    wc.hCursor = LoadCursorW(nullptr, IDC_ARROW);
    wc.hbrBackground = backgroundBrush_;
    wc.hIcon = theme::appIcon(GetSystemMetrics(SM_CXICON));
    wc.hIconSm = theme::appIcon(GetSystemMetrics(SM_CXSMICON));
    wc.lpszClassName = kWindowClass;
    RegisterClassExW(&wc);

    const DWORD style = WS_OVERLAPPED | WS_CAPTION | WS_SYSMENU;
    RECT frame{0, 0, kClientWidth, kClientHeight};
    AdjustWindowRect(&frame, style, FALSE);
    const int width = frame.right - frame.left;
    const int height = frame.bottom - frame.top;

    // Centralizada no monitor do cursor (onde o usuário está olhando).
    POINT cursor{};
    GetCursorPos(&cursor);
    MONITORINFO info{sizeof(info)};
    GetMonitorInfoW(MonitorFromPoint(cursor, MONITOR_DEFAULTTOPRIMARY), &info);
    const RECT& work = info.rcWork;
    const int x = work.left + ((work.right - work.left) - width) / 2;
    const int y = work.top + ((work.bottom - work.top) - height) / 2;

    // Sem dono: a janela principal fica escondida; assim esta aparece na barra de tarefas.
    hwnd_ = CreateWindowExW(WS_EX_APPWINDOW, kWindowClass, L"Atualização do Qlip", style, x, y, width, height, nullptr, nullptr,
                            instance_, this);
    if (!hwnd_) {
        QLOG_ERROR(L"Falha ao criar a janela de atualização.");
        return false;
    }
    theme::applyDarkTitleBar(hwnd_);

    titleFont_ = theme::createFont(22, FW_SEMIBOLD);
    bodyFont_ = theme::createFont(13);
    labelFont_ = theme::createFont(12, FW_SEMIBOLD);
    buttonFont_ = theme::createFont(14, FW_SEMIBOLD);

    title_ = makeStatic(hwnd_, instance_, L"Nova versão do Qlip", RECT{28, 22, 472, 52});
    subtitle_ = makeStatic(hwnd_, instance_, L"", RECT{28, 58, 472, 78});
    notesLabel_ = makeStatic(hwnd_, instance_, L"NOVIDADES", RECT{40, 104, 300, 122});
    notes_ = CreateWindowExW(0, L"EDIT", L"", WS_CHILD | WS_VISIBLE | WS_VSCROLL | ES_MULTILINE | ES_READONLY | ES_AUTOVSCROLL,
                             40, 128, 420, 152, hwnd_, nullptr, instance_, nullptr);
    SetWindowTheme(notes_, L"DarkMode_Explorer", nullptr);  // barra de rolagem escura
    status_ = makeStatic(hwnd_, instance_, L"", RECT{24, 302, 476, 322});
    skipButton_ = makeButton(hwnd_, instance_, L"Pular esta versão", kSkipRect, kIdSkip);
    laterButton_ = makeButton(hwnd_, instance_, L"Depois", kLaterRect, kIdLater);
    updateButton_ = makeButton(hwnd_, instance_, L"Atualizar agora", kUpdateRect, kIdUpdate);

    SendMessageW(title_, WM_SETFONT, reinterpret_cast<WPARAM>(titleFont_), TRUE);
    for (HWND control : {subtitle_, notes_, status_}) SendMessageW(control, WM_SETFONT, reinterpret_cast<WPARAM>(bodyFont_), TRUE);
    SendMessageW(notesLabel_, WM_SETFONT, reinterpret_cast<WPARAM>(labelFont_), TRUE);
    for (HWND button : {skipButton_, laterButton_, updateButton_}) {
        SendMessageW(button, WM_SETFONT, reinterpret_cast<WPARAM>(buttonFont_), TRUE);
    }
    return true;
}

void UpdateWindow::open(const std::wstring& version, const std::wstring& current, const std::wstring& notes, bool installMode,
                        bool activate) {
    if (!hwnd_ && !create()) return;
    installMode_ = installMode;
    const std::wstring subtitle = L"Versão " + version + L" disponível  ·  você usa a " + current;
    SetWindowTextW(subtitle_, subtitle.c_str());
    SetWindowTextW(notes_, notes.empty() ? L"Sem descrição nesta versão." : notes.c_str());
    SetWindowTextW(updateButton_, installMode ? L"Atualizar agora" : L"Baixar no site");
    setProgress(-1);
    setStatus(installMode ? L"O Qlip fecha, instala a nova versão e abre de novo sozinho."
                          : L"Esta é a versão portátil: baixe a nova no site e substitua os arquivos.",
              false);
    ShowWindow(hwnd_, activate ? SW_SHOWNORMAL : SW_SHOWNOACTIVATE);
    if (activate) SetForegroundWindow(hwnd_);
}

void UpdateWindow::close() {
    if (hwnd_) ShowWindow(hwnd_, SW_HIDE);
}

bool UpdateWindow::isVisible() const {
    return hwnd_ && IsWindowVisible(hwnd_);
}

void UpdateWindow::setStatus(const std::wstring& text, bool warning) {
    if (!hwnd_) return;
    statusWarning_ = warning;
    SetWindowTextW(status_, text.c_str());
    InvalidateRect(status_, nullptr, TRUE);
}

void UpdateWindow::setProgress(int percent) {
    if (!hwnd_) return;
    percent_ = percent;
    const bool busy = percent >= 0;
    EnableWindow(updateButton_, !busy);
    EnableWindow(skipButton_, !busy);
    SetWindowTextW(laterButton_, busy ? L"Cancelar" : L"Depois");
    InvalidateRect(laterButton_, nullptr, FALSE);
    if (busy) setStatus(L"Baixando a atualização…  " + std::to_wstring(percent) + L"%", false);
    InvalidateRect(hwnd_, &kProgressRect, TRUE);
}

void UpdateWindow::drawBackground(HDC dc, const RECT& client) const {
    FillRect(dc, &client, backgroundBrush_);
    theme::fillRoundRect(dc, kNotesCard, 12, theme::kSurface, theme::kBorder);
    if (percent_ >= 0) {
        theme::fillRoundRect(dc, kProgressRect, 2, theme::kBorder);
        RECT done = kProgressRect;
        done.right = done.left + (kProgressRect.right - kProgressRect.left) * percent_ / 100;
        if (done.right > done.left) theme::fillRoundRect(dc, done, 2, theme::kAccent);
    }
}

void UpdateWindow::drawButton(const DRAWITEMSTRUCT& item) const {
    const bool pressed = (item.itemState & ODS_SELECTED) != 0;
    const bool disabled = (item.itemState & ODS_DISABLED) != 0;
    const bool primary = item.CtlID == kIdUpdate;
    RECT rect = item.rcItem;
    FillRect(item.hDC, &rect, backgroundBrush_);
    COLORREF fill = primary ? (pressed ? theme::kAccentPressed : theme::kAccent) : (pressed ? theme::kSurfaceHover : theme::kInput);
    if (disabled) fill = theme::kSurface;
    theme::fillRoundRect(item.hDC, rect, 10, fill, primary && !disabled ? CLR_NONE : theme::kBorder);

    wchar_t text[64]{};
    GetWindowTextW(item.hwndItem, text, 64);
    SetBkMode(item.hDC, TRANSPARENT);
    SetTextColor(item.hDC, disabled ? theme::kTextMuted : theme::kText);
    HGDIOBJ previous = SelectObject(item.hDC, buttonFont_);
    DrawTextW(item.hDC, text, -1, &rect, DT_CENTER | DT_VCENTER | DT_SINGLELINE);
    SelectObject(item.hDC, previous);
}

LRESULT CALLBACK UpdateWindow::wndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    UpdateWindow* self = nullptr;
    if (msg == WM_NCCREATE) {
        self = static_cast<UpdateWindow*>(reinterpret_cast<CREATESTRUCTW*>(lParam)->lpCreateParams);
        SetWindowLongPtrW(hwnd, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(self));
    } else {
        self = reinterpret_cast<UpdateWindow*>(GetWindowLongPtrW(hwnd, GWLP_USERDATA));
    }
    if (self) return self->handleMessage(hwnd, msg, wParam, lParam);
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}

LRESULT UpdateWindow::handleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam) {
    switch (msg) {
        case WM_COMMAND:
            if (HIWORD(wParam) != BN_CLICKED) break;
            switch (LOWORD(wParam)) {
                case kIdUpdate:
                    if (callbacks_.onUpdate) callbacks_.onUpdate();
                    return 0;
                case kIdLater:
                    if (callbacks_.onLater) callbacks_.onLater();
                    return 0;
                case kIdSkip:
                    if (callbacks_.onSkip) callbacks_.onSkip();
                    return 0;
            }
            break;

        case WM_ERASEBKGND: {
            RECT client{};
            GetClientRect(hwnd, &client);
            drawBackground(reinterpret_cast<HDC>(wParam), client);
            return 1;
        }

        case WM_CTLCOLORSTATIC: {
            // Campo de novidades (EDIT somente leitura também chega aqui) e rótulo ficam sobre o card.
            HDC dc = reinterpret_cast<HDC>(wParam);
            const HWND control = reinterpret_cast<HWND>(lParam);
            const bool onCard = control == notes_ || control == notesLabel_;
            SetBkColor(dc, onCard ? theme::kSurface : theme::kBackground);
            COLORREF color = theme::kTextMuted;
            if (control == title_ || control == notes_) color = theme::kText;
            if (control == status_ && statusWarning_) color = theme::kWarning;
            SetTextColor(dc, color);
            return reinterpret_cast<LRESULT>(onCard ? surfaceBrush_ : backgroundBrush_);
        }

        case WM_DRAWITEM: {
            const auto* item = reinterpret_cast<const DRAWITEMSTRUCT*>(lParam);
            if (item->CtlType == ODT_BUTTON) {
                drawButton(*item);
                return TRUE;
            }
            break;
        }

        case WM_CLOSE:
            if (callbacks_.onLater) callbacks_.onLater();
            return 0;

        case WM_DESTROY:
            return 0;
    }
    return DefWindowProcW(hwnd, msg, wParam, lParam);
}
