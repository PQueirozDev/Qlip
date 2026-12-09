#pragma once

#include <functional>
#include <string>

#include <windows.h>

// Janela "Nova versão do Qlip": novidades da release, andamento do download e as escolhas
// (atualizar agora, depois, pular esta versão). Só interface: quem baixa e instala é o Application.
class UpdateWindow {
public:
    struct Callbacks {
        std::function<void()> onUpdate;  // "Atualizar agora" (na versão portátil, "Baixar no site")
        std::function<void()> onLater;   // "Depois", "Cancelar" ou fechar a janela
        std::function<void()> onSkip;    // "Pular esta versão"
    };

    UpdateWindow(HINSTANCE instance, Callbacks callbacks);
    ~UpdateWindow();

    // installMode: baixa e instala sozinho; senão o botão abre a página da release (versão portátil).
    // activate: traz para a frente (abertura pelo usuário); false não tira o foco de quem está usando o PC.
    void open(const std::wstring& version, const std::wstring& current, const std::wstring& notes, bool installMode, bool activate);
    void close();
    bool isVisible() const;
    // Linha de estado acima dos botões (warning em âmbar).
    void setStatus(const std::wstring& text, bool warning);
    // percent 0–100: download em andamento (botões travados, "Depois" vira "Cancelar"); -1: parado.
    void setProgress(int percent);

private:
    static LRESULT CALLBACK wndProc(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    LRESULT handleMessage(HWND hwnd, UINT msg, WPARAM wParam, LPARAM lParam);
    bool create();
    void drawBackground(HDC dc, const RECT& client) const;
    void drawButton(const DRAWITEMSTRUCT& item) const;

    HINSTANCE instance_;
    Callbacks callbacks_;
    HWND hwnd_ = nullptr;
    HWND title_ = nullptr;
    HWND subtitle_ = nullptr;
    HWND notesLabel_ = nullptr;
    HWND notes_ = nullptr;
    HWND status_ = nullptr;
    HWND updateButton_ = nullptr;
    HWND laterButton_ = nullptr;
    HWND skipButton_ = nullptr;
    HBRUSH backgroundBrush_ = nullptr;
    HBRUSH surfaceBrush_ = nullptr;
    HFONT titleFont_ = nullptr;
    HFONT bodyFont_ = nullptr;
    HFONT labelFont_ = nullptr;
    HFONT buttonFont_ = nullptr;
    bool installMode_ = true;
    bool statusWarning_ = false;
    int percent_ = -1;
};
