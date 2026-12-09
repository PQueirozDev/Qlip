#pragma once

#include <string>

#include <windows.h>

// Aviso rápido no canto do monitor do jogo ("Clipe salvo", "Replay ligado"), como o da NVIDIA.
// Não pega foco nem cliques, some sozinho e fica fora das gravações (WDA_EXCLUDEFROMCAPTURE).
class ToastWindow {
public:
    explicit ToastWindow(HINSTANCE instance);
    ~ToastWindow();

    // Mostra (ou troca) o aviso por durationMs. detail: segunda linha opcional, mais discreta (ex.: nome do arquivo).
    // dot: cor da bolinha à esquerda.
    void show(const std::wstring& text, const std::wstring& detail, COLORREF dot, UINT durationMs = 2800);
    void hide();

private:
    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    bool ensureWindow();
    void paint(HDC target);
    int px(int logical) const { return MulDiv(logical, dpi_, 96); }

    HINSTANCE instance_;
    HWND hwnd_ = nullptr;
    HFONT font_ = nullptr;
    HFONT detailFont_ = nullptr;
    int fontDpi_ = 0;
    int dpi_ = 96;
    std::wstring text_;
    std::wstring detail_;
    COLORREF dot_ = 0;
};
