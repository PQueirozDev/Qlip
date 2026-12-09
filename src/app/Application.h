#pragma once

#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include <windows.h>

#include "config/SettingsManager.h"
#include "recording/CapturePipeline.h"
#include "recording/RecordingManager.h"
#include "replay/ReplayManager.h"
#include "ui/LibraryWindow.h"
#include "ui/MainWindow.h"
#include "ui/OverlayWindow.h"
#include "ui/ToastWindow.h"
#include "ui/SettingsWindow.h"
#include "ui/SoundCues.h"
#include "ui/TrayIcon.h"
#include "ui/UpdateWindow.h"
#include "update/Updater.h"

// Ciclo de vida do app: instância única, configurações, janela, bandeja, atalhos, gravação e replay.
class Application {
public:
    explicit Application(HINSTANCE instance);
    ~Application();

    // Retorna o código de saída do processo.
    int run();

private:
    static constexpr int kHotkeyRecord = 1;
    static constexpr int kHotkeyReplay = 2;
    static constexpr int kHotkeySave = 3;
    static constexpr int kHotkeyOverlay = 4;

    // Aviso de uma ação ou falha. Aparece no painel (ou no canto da tela, com o painel fechado) e, conforme as
    // configurações, toca um som e vira notificação do Windows. Falhas (Warning + system) aparecem sempre:
    // substituem as caixas de mensagem, que tiravam o foco do jogo.
    struct Notice {
        enum class Tone { Info, Recording, Success, Warning };
        std::wstring text;           // linha principal (ex.: "Clipe salvo")
        std::wstring detail;         // segunda linha opcional (ex.: nome do arquivo ou o motivo da falha)
        Tone tone = Tone::Info;
        sounds::Cue cue = sounds::Cue::None;
        bool system = false;         // também vira notificação do Windows
        std::filesystem::path file;  // clicar na notificação mostra este arquivo na pasta
        bool openUpdate = false;     // clicar na notificação abre a janela de atualização (aparece sempre)
    };

    bool acquireSingleInstance();
    void requestExit();

    void toggleRecording();
    void startRecording();
    void stopRecording();
    void toggleReplay();
    void saveClip();
    // Pode ser chamado de qualquer thread; a entrega (som, canto da tela, Windows) acontece no updateStatus().
    void notify(Notice notice);
    // showToast: este é o aviso da leva que aparece no canto da tela.
    void deliver(const Notice& notice, bool showToast);
    void updateStatus();
    void handleRecordingEvent();
    // Avisa o resultado da gravação que terminou de finalizar (arquivo salvo ou erro), uma vez só.
    void announceFinishedRecording();
    void openNotification();

    // Atualizações: resultados do Updater chegam pela mensagem kMsgUpdateEvent da janela principal.
    void handleUpdateEvent();
    void handleUpdateCheck(const Updater::CheckResult& result);
    void showUpdateWindow(bool activate);
    void startUpdate();
    void launchInstaller(const std::filesystem::path& installer);
    // A release pode ser instalada aqui (cópia do instalador, com Qlip-Setup.exe e hash na release)?
    static bool canInstall(const Updater::Release& release);
    void registerHotkeys();
    void unregisterHotkeys();
    void applySettings(const Settings& settings);
    CapturePipeline::Options captureOptions() const;
    CapturePipeline::Callbacks pipelineCallbacks();
    // Pipeline para um novo uso: compartilha `other` se a saída for a mesma, senão inicia um novo.
    std::shared_ptr<CapturePipeline> acquirePipeline(const CapturePipeline::Options& options,
                                                     const std::shared_ptr<CapturePipeline>& other, std::wstring* error);
    // Solta o pipeline de um uso; para se `other` não o usa.
    void releasePipeline(std::shared_ptr<CapturePipeline>& pipeline, const std::shared_ptr<CapturePipeline>& other);
    void reapPipelines();
    void shutdownCapture();

    HINSTANCE instance_;
    HANDLE singleInstanceMutex_ = nullptr;
    SettingsManager settings_;

    // Gravação e replay usam threads próprias, que chamam a UI via PostMessage.
    std::unique_ptr<RecordingManager> recording_;
    std::unique_ptr<ReplayManager> replay_;
    // Pipeline de cada uso (o mesmo objeto quando compartilhado). Só a thread da UI mexe.
    std::shared_ptr<CapturePipeline> recordPipeline_;
    std::shared_ptr<CapturePipeline> replayPipeline_;
    // Pipelines parados ainda finalizando: destruídos quando ficam ociosos, sem bloquear a UI.
    std::vector<std::shared_ptr<CapturePipeline>> retiredPipelines_;
    std::mutex eventMutex_;
    std::wstring pendingFatal_;
    std::vector<std::pair<CapturePipeline*, std::wstring>> pendingPipelineFatal_;
    // Aviso temporário do painel (ex.: "Clipe salvo"), até noticeUntil_.
    std::wstring notice_;
    uint64_t noticeUntil_ = 0;
    // Avisos ainda não entregues (som, canto da tela, Windows): a thread da UI esvazia no updateStatus().
    std::vector<Notice> pendingNotices_;
    // Só a thread da UI usa: arquivo da última notificação do Windows e gravação parada esperando o resultado.
    std::filesystem::path notifiedFile_;
    bool notifiedUpdate_ = false;
    bool awaitingRecordingResult_ = false;

    // Vindo da thread do Updater (sob updateMutex_), consumido em handleUpdateEvent().
    std::mutex updateMutex_;
    std::vector<Updater::CheckResult> pendingChecks_;
    int pendingPercent_ = -1;
    bool downloadDone_ = false;
    bool downloadOk_ = false;
    std::filesystem::path downloadedFile_;
    std::wstring downloadError_;
    // Só a thread da UI usa.
    std::optional<Updater::Release> availableRelease_;
    std::wstring announcedVersion_;  // versão já oferecida nesta sessão (a consulta de 6 h não repete)
    bool downloading_ = false;

    std::unique_ptr<MainWindow> mainWindow_;
    std::unique_ptr<TrayIcon> trayIcon_;
    std::unique_ptr<SettingsWindow> settingsWindow_;
    std::unique_ptr<LibraryWindow> library_;
    std::unique_ptr<OverlayWindow> overlay_;
    std::unique_ptr<ToastWindow> toast_;
    std::unique_ptr<UpdateWindow> updateWindow_;
    std::unique_ptr<Updater> updater_;
};
