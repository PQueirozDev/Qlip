#include "app/Application.h"

#include <cstdio>

#include <shellapi.h>

#include "config/Startup.h"
#include "ui/Theme.h"
#include "utils/Logger.h"
#include "utils/Text.h"

namespace {

constexpr wchar_t kSingleInstanceName[] = L"Local\\Qlip.SingleInstance";
constexpr uint64_t kNoticeMs = 4000;
constexpr UINT kToastMs = 2800;
constexpr UINT kWarningToastMs = 5000;  // falhas ficam mais tempo no canto: o texto é maior

std::wstring hhmmss(uint64_t totalSeconds) {
    wchar_t buffer[32]{};
    swprintf_s(buffer, L"%02llu:%02llu:%02llu", static_cast<unsigned long long>(totalSeconds / 3600),
               static_cast<unsigned long long>((totalSeconds / 60) % 60), static_cast<unsigned long long>(totalSeconds % 60));
    return buffer;
}

}  // namespace

Application::Application(HINSTANCE instance) : instance_(instance) {}

Application::~Application() {
    // Gravação e replay devem estar encerrados antes de a janela sumir (os eventos usam a janela).
    shutdownCapture();
    // Antes das janelas: a thread do Updater avisa a janela principal.
    updater_.reset();
    updateWindow_.reset();
    recording_.reset();
    replay_.reset();
    overlay_.reset();
    toast_.reset();
    library_.reset();
    settingsWindow_.reset();
    trayIcon_.reset();
    mainWindow_.reset();
    if (singleInstanceMutex_) CloseHandle(singleInstanceMutex_);
    Logger::instance().stop();
}

bool Application::acquireSingleInstance() {
    singleInstanceMutex_ = CreateMutexW(nullptr, FALSE, kSingleInstanceName);
    if (GetLastError() == ERROR_ALREADY_EXISTS) {
        // Já existe uma instância: abrir o Qlip de novo (atalho, menu Iniciar) mostra o painel dela.
        if (HWND existing = FindWindowW(L"QlipMainWindow", nullptr)) {
            DWORD processId = 0;
            GetWindowThreadProcessId(existing, &processId);
            AllowSetForegroundWindow(processId);  // esta instância tem o foco; repassa para a outra abrir o painel
            PostMessageW(existing, RegisterWindowMessageW(MainWindow::kShowPanelMessageName), 0, 0);
        }
        return false;
    }
    return singleInstanceMutex_ != nullptr;
}

void Application::requestExit() {
    PostQuitMessage(0);
}

int Application::run() {
    SettingsManager::migrateLegacyAppData();  // antes do log: a pasta do log também é migrada
    Logger::instance().start(SettingsManager::appDataDir() / L"logs" / L"qlip.log");
    QLOG_INFO(L"Qlip iniciando.");

    if (!acquireSingleInstance()) {
        QLOG_INFO(L"Outra instância já está em execução; encerrando esta.");
        return 0;
    }

    if (!settings_.load()) {
        // Primeiro uso ou arquivo inválido: grava o padrão para o usuário poder editar.
        QLOG_INFO(L"Configurações ausentes ou inválidas; usando padrão.");
        settings_.save();
    }

    // Recupera gravações interrompidas por uma queda antes de começar a gravar de novo.
    RecordingManager::recoverLeftovers(settings_.recordingsFolder());

    RecordingManager::Callbacks recordingCallbacks;
    recordingCallbacks.onFinished = [this] {
        if (mainWindow_) mainWindow_->postRecordingEvent();
    };
    recordingCallbacks.onFatal = [this](const std::wstring& reason) {
        {
            std::lock_guard lock(eventMutex_);
            pendingFatal_ = reason;
        }
        if (mainWindow_) mainWindow_->postRecordingEvent();
    };
    recording_ = std::make_unique<RecordingManager>(std::move(recordingCallbacks));

    ReplayManager::Callbacks replayCallbacks;
    replayCallbacks.onClipSaved = [this](const std::filesystem::path& file) {
        notify({L"Clipe salvo", file.filename().wstring(), Notice::Tone::Success, sounds::Cue::ClipSaved, true, file});
        if (mainWindow_) mainWindow_->postRecordingEvent();
    };
    replayCallbacks.onClipError = [this](const std::wstring& error) {
        notify({L"Erro ao salvar o clipe", error, Notice::Tone::Warning, sounds::Cue::Error, true});
        if (mainWindow_) mainWindow_->postRecordingEvent();
    };
    replay_ = std::make_unique<ReplayManager>(std::move(replayCallbacks));

    MainWindow::Callbacks windowCallbacks;
    windowCallbacks.onTrayEvent = [this](LPARAM lParam) {
        if (trayIcon_) trayIcon_->handleMessage(lParam);
    };
    windowCallbacks.onTaskbarRecreated = [this] {
        // O Explorer reiniciou e removeu o ícone: recria para não perder o acesso ao app.
        if (trayIcon_ && mainWindow_) trayIcon_->create(mainWindow_->handle());
    };
    windowCallbacks.canHideToTray = [this] {
        return trayIcon_ && trayIcon_->isAdded();
    };
    windowCallbacks.onRecordClicked = [this] { toggleRecording(); };
    windowCallbacks.onSaveClipClicked = [this] { saveClip(); };
    windowCallbacks.onLibraryClicked = [this] {
        if (library_) library_->open();
    };
    windowCallbacks.onSettingsClicked = [this] {
        if (settingsWindow_) settingsWindow_->open(settings_.settings());
    };
    windowCallbacks.onHotkey = [this](int id) {
        if (id == kHotkeyRecord) toggleRecording();
        if (id == kHotkeyReplay) toggleReplay();
        if (id == kHotkeySave) saveClip();
        if (id == kHotkeyOverlay && overlay_) overlay_->toggle();
    };
    windowCallbacks.onTimer = [this] { updateStatus(); };
    windowCallbacks.onRecordingEvent = [this] { handleRecordingEvent(); };
    windowCallbacks.onShowPanelRequested = [this] {
        if (overlay_) overlay_->show();
    };
    windowCallbacks.onUpdateEvent = [this] { handleUpdateEvent(); };
    windowCallbacks.onExitRequested = [this] {
        QLOG_INFO(L"Encerramento pedido pelo instalador.");
        requestExit();
    };
    mainWindow_ = std::make_unique<MainWindow>(std::move(windowCallbacks));
    if (!mainWindow_->create(instance_)) return 1;

    SettingsWindow::Callbacks settingsCallbacks;
    settingsCallbacks.onSaved = [this](const Settings& saved) { applySettings(saved); };
    // Durante a captura de uma tecla, os atalhos globais são soltos: senão a tecla dispararia a ação.
    settingsCallbacks.onCapturing = [this](bool capturing) {
        if (capturing) {
            unregisterHotkeys();
        } else {
            registerHotkeys();
            updateStatus();  // um atalho que não registrou avisa agora, não na próxima ação
        }
    };
    settingsWindow_ = std::make_unique<SettingsWindow>(instance_, mainWindow_->handle(), std::move(settingsCallbacks));

    library_ = std::make_unique<LibraryWindow>(instance_, mainWindow_->handle(), [this] {
        return LibraryWindow::Folders{settings_.recordingsFolder(), settings_.clipsFolder()};
    });

    OverlayWindow::Callbacks overlayCallbacks;
    overlayCallbacks.onToggleReplay = [this] { toggleReplay(); };
    overlayCallbacks.onSaveClip = [this] { saveClip(); };
    overlayCallbacks.onToggleRecording = [this] { toggleRecording(); };
    overlayCallbacks.onOpenLibrary = [this] {
        if (library_) library_->open();
    };
    overlayCallbacks.onOpenSettings = [this] {
        if (settingsWindow_) settingsWindow_->open(settings_.settings());
    };
    overlayCallbacks.onRefresh = [this] { updateStatus(); };
    overlay_ = std::make_unique<OverlayWindow>(instance_, std::move(overlayCallbacks));

    toast_ = std::make_unique<ToastWindow>(instance_);

    TrayIcon::Callbacks trayCallbacks;
    trayCallbacks.onShow = [this] { overlay_->show(); };
    trayCallbacks.onSettings = [this] { settingsWindow_->open(settings_.settings()); };
    trayCallbacks.onLibrary = [this] { library_->open(); };
    trayCallbacks.onExit = [this] { requestExit(); };
    trayCallbacks.onNotificationClicked = [this] { openNotification(); };
    trayCallbacks.onCheckUpdates = [this] {
        notify({L"Procurando atualizações…"});
        updateStatus();
        updater_->checkNow();
    };
    trayIcon_ = std::make_unique<TrayIcon>(std::move(trayCallbacks));
    if (!trayIcon_->create(mainWindow_->handle())) {
        QLOG_WARN(L"Bandeja indisponível; o painel continua no atalho.");
    }

    UpdateWindow::Callbacks updateWindowCallbacks;
    updateWindowCallbacks.onUpdate = [this] { startUpdate(); };
    updateWindowCallbacks.onLater = [this] {
        if (downloading_) {
            updater_->cancelDownload();
            downloading_ = false;
        }
        updateWindow_->close();
    };
    updateWindowCallbacks.onSkip = [this] {
        if (!availableRelease_) return;
        settings_.settings().skippedVersion = availableRelease_->version;
        settings_.save();
        updateWindow_->close();
        notify({L"Versão " + availableRelease_->version + L" pulada", L"Procurar atualizações, no menu da bandeja, ainda a mostra"});
        updateStatus();
    };
    updateWindow_ = std::make_unique<UpdateWindow>(instance_, std::move(updateWindowCallbacks));

    Updater::Callbacks updaterCallbacks;
    updaterCallbacks.onChecked = [this](const Updater::CheckResult& result) {
        {
            std::lock_guard lock(updateMutex_);
            pendingChecks_.push_back(result);
        }
        if (mainWindow_) mainWindow_->postUpdateEvent();
    };
    updaterCallbacks.onProgress = [this](int percent) {
        {
            std::lock_guard lock(updateMutex_);
            pendingPercent_ = percent;
        }
        if (mainWindow_) mainWindow_->postUpdateEvent();
    };
    updaterCallbacks.onDownloaded = [this](bool ok, const std::filesystem::path& installer, const std::wstring& error) {
        {
            std::lock_guard lock(updateMutex_);
            downloadDone_ = true;
            downloadOk_ = ok;
            downloadedFile_ = installer;
            downloadError_ = error;
        }
        if (mainWindow_) mainWindow_->postUpdateEvent();
    };
    updater_ = std::make_unique<Updater>(std::move(updaterCallbacks));
    // Consulta logo ao abrir (a janela de versão nova aparece quando ela responder) e depois a cada 6 h.
    updater_->setAutomatic(settings_.settings().checkUpdates);

    // A entrada de inicialização é refeita a cada abertura: acompanha a pasta do exe e o --background.
    if (settings_.settings().startWithWindows) startup::setEnabled(true);

    // Sem janela principal: a interface é o painel (Alt+P). Aberto pelo usuário, o Qlip já mostra o painel;
    // na inicialização com o Windows, só um aviso no canto.
    registerHotkeys();
    const std::wstring_view commandLine(GetCommandLineW());
    const bool background = commandLine.find(startup::kBackgroundArg) != std::wstring_view::npos;
    // Reaberto pelo instalador depois de uma atualização feita pelo próprio app.
    const bool updated = commandLine.find(Updater::kUpdatedArg) != std::wstring_view::npos;
    if (updated) {
        notify({L"Qlip atualizado", L"Agora na versão " + Updater::currentVersion(), Notice::Tone::Success, sounds::Cue::None, true});
        updateStatus();
    } else if (background) {
        notify({L"Qlip pronto", SettingsWindow::keyName(settings_.settings().hotkeyOverlay) + L" abre o painel"});
        updateStatus();
    } else {
        updateStatus();
        overlay_->show();
    }

    MSG msg{};
    int exitCode = 0;
    for (;;) {
        const BOOL result = GetMessageW(&msg, nullptr, 0, 0);
        if (result == -1) {
            QLOG_ERROR(L"Erro no loop de mensagens.");
            exitCode = 1;
            break;
        }
        if (result == 0) {
            exitCode = static_cast<int>(msg.wParam);
            break;
        }
        TranslateMessage(&msg);
        DispatchMessageW(&msg);
    }

    // Encerramento limpo: para gravação e replay, espera a finalização e libera os atalhos.
    shutdownCapture();
    UnregisterHotKey(mainWindow_->handle(), kHotkeyRecord);
    UnregisterHotKey(mainWindow_->handle(), kHotkeyReplay);
    UnregisterHotKey(mainWindow_->handle(), kHotkeySave);
    UnregisterHotKey(mainWindow_->handle(), kHotkeyOverlay);

    QLOG_INFO(L"Qlip encerrando.");
    return exitCode;
}

void Application::registerHotkeys() {
    const Settings& s = settings_.settings();
    struct Binding {
        int id;
        unsigned hotkey;
        const wchar_t* action;
    };
    const Binding bindings[] = {
        {kHotkeyRecord, s.hotkeyRecord, L"gravar"},
        {kHotkeyReplay, s.hotkeyReplay, L"replay"},
        {kHotkeySave, s.hotkeySave, L"salvar clipe"},
        {kHotkeyOverlay, s.hotkeyOverlay, L"painel no jogo"},
    };

    // Solta todos antes: trocar teclas entre duas ações (ex.: F8 ↔ F9) falharia com a antiga ainda registrada.
    unregisterHotkeys();
    for (const Binding& binding : bindings) {
        if (!RegisterHotKey(mainWindow_->handle(), binding.id, hotkeyMods(binding.hotkey) | MOD_NOREPEAT, hotkeyVk(binding.hotkey))) {
            // Outro app já usa a tecla: informa em vez de falhar em silêncio.
            const std::wstring label = SettingsWindow::keyName(binding.hotkey) + L" (" + binding.action + L")";
            notify({L"Atalho em uso", label + L" está em uso por outro aplicativo", Notice::Tone::Warning, sounds::Cue::None, true});
            QLOG_WARN(L"Não foi possível registrar o atalho " + label + L".");
        }
    }
}

void Application::unregisterHotkeys() {
    for (int id : {kHotkeyRecord, kHotkeyReplay, kHotkeySave, kHotkeyOverlay}) {
        UnregisterHotKey(mainWindow_->handle(), id);
    }
}

void Application::applySettings(const Settings& settings) {
    // A janela de configurações salvou a cópia que abriu: uma versão pulada depois disso continua pulada.
    const std::wstring skipped = settings_.settings().skippedVersion;
    settings_.settings() = settings;
    if (settings.skippedVersion != skipped) {
        settings_.settings().skippedVersion = skipped;
        settings_.save();
    }
    if (updater_) updater_->setAutomatic(settings.checkUpdates);
    registerHotkeys();
    if (!startup::setEnabled(settings.startWithWindows)) {
        QLOG_WARN(L"Não foi possível alterar a inicialização com o Windows.");
        MessageBoxW(mainWindow_->handle(), L"Não foi possível alterar a inicialização com o Windows.", L"Qlip", MB_OK | MB_ICONWARNING);
    }
    if (recording_ && recording_->isRecording()) {
        QLOG_INFO(L"Configurações salvas; valem a partir da próxima gravação.");
    }
    updateStatus();
}

CapturePipeline::Options Application::captureOptions() const {
    const Settings& s = settings_.settings();
    CapturePipeline::Options options;
    options.captureWindow = s.captureWindow;
    options.monitorDevice = s.monitorDevice;
    options.micDeviceId = s.micDeviceId;
    options.excludeWindow = mainWindow_->handle();
    options.recordGameAudio = s.recordGameAudio;
    options.recordMicAudio = s.recordMicAudio;
    options.gameVolume = s.gameVolume;
    options.micVolume = s.micVolume;
    return options;
}

void Application::toggleRecording() {
    if (recording_->isRecording()) {
        stopRecording();
    } else if (!recording_->isFinalizing()) {
        startRecording();
    }
}

CapturePipeline::Callbacks Application::pipelineCallbacks() {
    CapturePipeline::Callbacks callbacks;
    callbacks.onFatal = [this](CapturePipeline* pipeline, const std::wstring& reason) {
        {
            std::lock_guard lock(eventMutex_);
            pendingPipelineFatal_.emplace_back(pipeline, reason);
        }
        if (mainWindow_) mainWindow_->postRecordingEvent();
    };
    // Finalização terminou: a thread da UI recolhe o pipeline (destruí-lo agora não bloqueia).
    callbacks.onIdle = [this](CapturePipeline*) {
        if (mainWindow_) mainWindow_->postRecordingEvent();
    };
    return callbacks;
}

std::shared_ptr<CapturePipeline> Application::acquirePipeline(const CapturePipeline::Options& options,
                                                              const std::shared_ptr<CapturePipeline>& other,
                                                              std::wstring* error) {
    reapPipelines();
    // Mesmo vídeo, áudio e alvo do pipeline já ativo: compartilha (uma sessão de captura e de encoder só).
    // No modo "só o jogo", só se o jogo em primeiro plano ainda for a janela que ele captura.
    if (other && other->isRunning() && other->options().sameOutput(options) &&
        (!options.captureWindow || other->targetWindow() == CapturePipeline::findTargetWindow(options.excludeWindow))) {
        QLOG_INFO(L"Usando o pipeline de captura já ativo (gravação e replay compartilhados).");
        return other;
    }
    auto pipeline = std::make_shared<CapturePipeline>(pipelineCallbacks());
    if (!pipeline->start(options, error)) return nullptr;
    return pipeline;
}

void Application::releasePipeline(std::shared_ptr<CapturePipeline>& pipeline, const std::shared_ptr<CapturePipeline>& other) {
    if (!pipeline) return;
    // Ainda usado pelo outro (gravação ou replay): continua rodando. Senão para, e a finalização
    // (até ~0,3 s, a folga do áudio) roda fora da UI; o objeto é recolhido quando ficar ocioso.
    if (pipeline != other) {
        pipeline->stop();
        retiredPipelines_.push_back(pipeline);
    }
    pipeline.reset();
    reapPipelines();
}

void Application::reapPipelines() {
    std::erase_if(retiredPipelines_, [](const std::shared_ptr<CapturePipeline>& p) { return p->isIdle(); });
}

void Application::shutdownCapture() {
    if (recording_ && recording_->isRecording()) recording_->stop();
    if (replay_) replay_->stop();
    for (auto* pipeline : {&recordPipeline_, &replayPipeline_}) {
        if (!*pipeline) continue;
        (*pipeline)->stop();
        retiredPipelines_.push_back(*pipeline);
        pipeline->reset();
    }
    for (auto& pipeline : retiredPipelines_) {
        pipeline->stop();
        pipeline->waitForIdle();
    }
    retiredPipelines_.clear();
    // Os pipelines já avisaram os destinos: falta só o remux da gravação e um clipe em andamento.
    if (recording_) recording_->waitForIdle();
    if (replay_) replay_->waitForIdle();
}

void Application::startRecording() {
    const Settings& s = settings_.settings();

    CapturePipeline::Options options = captureOptions();
    options.fps = s.recordFps;
    options.height = s.resolutionHeight;
    options.bitrateKbps = qualityBitrateKbps(s.recordQuality);

    // A gravação anterior terminou de finalizar, mas o evento ainda não chegou: avisa o arquivo dela antes.
    announceFinishedRecording();
    // Um pipeline de uma gravação que terminou sozinha (o evento ainda não chegou) é solto antes.
    releasePipeline(recordPipeline_, replayPipeline_);
    std::wstring error;
    auto pipeline = acquirePipeline(options, replay_->isActive() ? replayPipeline_ : nullptr, &error);
    if (pipeline && recording_->start(pipeline, settings_.recordingsFolder(), &error)) recordPipeline_ = pipeline;
    if (!recordPipeline_) {
        if (pipeline) releasePipeline(pipeline, replayPipeline_);
        // Aviso em vez de caixa de mensagem: no meio do jogo, a caixa tiraria o foco (e minimizaria a tela cheia).
        notify({L"Não foi possível gravar", error, Notice::Tone::Warning, sounds::Cue::Error, true});
        updateStatus();
        return;
    }

    mainWindow_->setRecording(true);
    notify({L"Gravando", SettingsWindow::keyName(s.hotkeyRecord) + L" para parar", Notice::Tone::Recording, sounds::Cue::RecordStart});
    updateStatus();
}

void Application::stopRecording() {
    recording_->stop();
    releasePipeline(recordPipeline_, replayPipeline_);
    mainWindow_->setRecording(false);
    awaitingRecordingResult_ = true;
    notify({L"Finalizando a gravação…", L"", Notice::Tone::Info, sounds::Cue::RecordStop});
    updateStatus();
}

void Application::announceFinishedRecording() {
    if (!awaitingRecordingResult_ || recording_->isRecording() || recording_->isFinalizing()) return;
    awaitingRecordingResult_ = false;
    const auto file = recording_->lastFile();
    if (!file.empty()) {
        notify({L"Gravação salva", file.filename().wstring(), Notice::Tone::Success, sounds::Cue::None, true, file});
    } else if (!recording_->lastError().empty()) {
        notify({L"Erro ao salvar a gravação", recording_->lastError(), Notice::Tone::Warning, sounds::Cue::Error, true});
    }
}

void Application::toggleReplay() {
    if (replay_->isActive()) {
        replay_->stop();
        releasePipeline(replayPipeline_, recordPipeline_);
        notify({L"Replay desligado", L"", Notice::Tone::Info, sounds::Cue::ReplayOff});
        updateStatus();
        return;
    }

    // Replay usa as configurações de clipe: FPS e qualidade próprios; a duração é a do replay.
    const Settings& s = settings_.settings();
    CapturePipeline::Options options = captureOptions();
    options.fps = s.clipFps;
    options.height = s.resolutionHeight;
    options.bitrateKbps = qualityBitrateKbps(s.clipQuality);

    // Um replay que parou sozinho (o evento ainda não chegou) solta o pipeline antes.
    replay_->stop();
    releasePipeline(replayPipeline_, recordPipeline_);
    std::wstring error;
    auto pipeline = acquirePipeline(options, recording_->isRecording() ? recordPipeline_ : nullptr, &error);
    if (pipeline && replay_->start(pipeline, s.replaySeconds, &error)) replayPipeline_ = pipeline;
    if (!replayPipeline_) {
        if (pipeline) releasePipeline(pipeline, recordPipeline_);
        notify({L"Não foi possível ligar o replay", error, Notice::Tone::Warning, sounds::Cue::Error, true});
        updateStatus();
        return;
    }
    notify({L"Replay ligado",
            L"Últimos " + std::to_wstring(s.replaySeconds) + L" s  ·  " + SettingsWindow::keyName(s.hotkeySave) + L" salva o clipe",
            Notice::Tone::Info, sounds::Cue::ReplayOn});
    updateStatus();
}

void Application::saveClip() {
    if (!replay_->isActive()) {
        notify({L"O replay está desligado",
                L"Ligue com " + SettingsWindow::keyName(settings_.settings().hotkeyReplay) + L" antes de salvar clipes",
                Notice::Tone::Warning, sounds::Cue::Error});
        updateStatus();
        return;
    }

    std::wstring error;
    if (!replay_->saveClip(settings_.clipsFolder(), &error)) {
        notify({L"Clipe não salvo", error, Notice::Tone::Warning, sounds::Cue::Error});
    } else {
        // O som e a notificação vêm quando o arquivo fica pronto (onClipSaved).
        notify({L"Salvando clipe…"});
    }
    updateStatus();
}

void Application::notify(Notice notice) {
    std::lock_guard lock(eventMutex_);
    notice_ = notice.detail.empty() ? notice.text : notice.text + L"  ·  " + notice.detail;
    noticeUntil_ = GetTickCount64() + kNoticeMs;
    pendingNotices_.push_back(std::move(notice));
}

void Application::deliver(const Notice& notice, bool showToast) {
    const Settings& s = settings_.settings();
    const bool warning = notice.tone == Notice::Tone::Warning;
    QLOG_INFO(L"Aviso: " + notice.text + (notice.detail.empty() ? L"" : L" · " + notice.detail));

    // Canto da tela só com o painel fechado (aberto, o próprio painel mostra o aviso). Falhas e versão nova aparecem sempre.
    const bool always = warning || notice.openUpdate;
    if (showToast && toast_ && (s.noticeToast || always) && !(overlay_ && overlay_->isVisible())) {
        const COLORREF dot = warning ? theme::kWarning
                                     : (notice.tone == Notice::Tone::Recording ? theme::kRecording : theme::kAccent);
        toast_->show(notice.text, notice.detail, dot, warning ? kWarningToastMs : kToastMs);
    }

    if (s.noticeSound) sounds::play(notice.cue);

    // Notificação do Windows: fica na central de notificações. Falhas que antes abriam caixa de mensagem vão sempre.
    if (notice.system && trayIcon_ && (s.noticeWindows || always)) {
        std::wstring body = notice.detail;
        if (!notice.file.empty()) body += L"\nClique para mostrar na pasta.";
        if (trayIcon_->notify(notice.text, body, warning)) {
            notifiedFile_ = notice.file;
            notifiedUpdate_ = notice.openUpdate;
        }
    }
}

void Application::openNotification() {
    if (notifiedUpdate_) {
        showUpdateWindow(true);
        return;
    }
    std::error_code ec;
    if (notifiedFile_.empty() || !std::filesystem::exists(notifiedFile_, ec)) {
        // Notificação de falha (sem arquivo) ou arquivo já apagado: abre o painel.
        if (overlay_) overlay_->show();
        return;
    }
    const std::wstring arguments = L"/select,\"" + notifiedFile_.wstring() + L"\"";
    ShellExecuteW(nullptr, L"open", L"explorer.exe", arguments.c_str(), nullptr, SW_SHOWNORMAL);
}

void Application::updateStatus() {
    const Settings& s = settings_.settings();
    std::wstring notice;
    std::vector<Notice> pending;
    {
        std::lock_guard lock(eventMutex_);
        if (GetTickCount64() < noticeUntil_) notice = notice_;
        pending.swap(pendingNotices_);
    }

    const bool recording = recording_->isRecording();
    const bool finalizing = recording_->isFinalizing();
    const bool replay = replay_->isActive();

    if (recording) {
        const auto total = static_cast<uint64_t>(recording_->elapsedSeconds());
        std::wstring detail = recording_->lastWarning();
        if (detail.empty()) {
            detail = L"Frames perdidos: " + std::to_wstring(recording_->droppedFrames()) +
                     (recording_->hasAudio() ? L"  ·  com áudio" : L"  ·  sem áudio");
        } else {
            detail = L"Aviso: " + detail;
        }
        mainWindow_->setState(MainWindow::RecordState::Recording);
        mainWindow_->setStatus(L"Gravando");
        mainWindow_->setTimer(hhmmss(total));
        mainWindow_->setDetail(notice.empty() ? detail : notice);
    } else if (finalizing) {
        mainWindow_->setState(MainWindow::RecordState::Finalizing);
        mainWindow_->setStatus(L"Finalizando");
        mainWindow_->setDetail(L"Salvando o arquivo…");
    } else if (replay) {
        // Sem contador: o replay guarda sempre os últimos N segundos; a tela só mostra quantos.
        mainWindow_->setState(MainWindow::RecordState::Replay);
        mainWindow_->setStatus(L"Replay ativo");
        mainWindow_->setTimer(L"Últimos " + std::to_wstring(s.replaySeconds) + L" s");
        mainWindow_->setDetail(notice.empty() ? SettingsWindow::keyName(s.hotkeySave) + L" salva o clipe  ·  " +
                                                    SettingsWindow::keyName(s.hotkeyOverlay) + L" abre o painel"
                                              : notice);
    } else {
        mainWindow_->setState(MainWindow::RecordState::Idle);
        mainWindow_->setStatus(L"Parado");
        mainWindow_->setTimer(L"00:00:00");
        mainWindow_->setDetail(notice.empty() ? SettingsWindow::keyName(s.hotkeyRecord) + L" grava  ·  " +
                                                    SettingsWindow::keyName(s.hotkeyReplay) + L" liga o replay  ·  " +
                                                    SettingsWindow::keyName(s.hotkeyOverlay) + L" painel"
                                              : notice);
    }

    // O cronômetro roda enquanto há gravação ou finalização; no replay, só para o aviso temporário expirar.
    mainWindow_->setTicking(recording || finalizing || replay);

    // Avisos novos: som e notificação do Windows, na ordem em que aconteceram. No canto da tela cabe um só:
    // o último, mas uma falha não é coberta por um aviso comum da mesma leva (ex.: "Atalho em uso" + "Qlip pronto").
    const Notice* toastNotice = nullptr;
    for (const Notice& pendingNotice : pending) {
        if (!toastNotice || pendingNotice.tone == Notice::Tone::Warning || toastNotice->tone != Notice::Tone::Warning) {
            toastNotice = &pendingNotice;
        }
    }
    for (const Notice& pendingNotice : pending) deliver(pendingNotice, &pendingNotice == toastNotice);

    if (overlay_ && overlay_->isVisible()) {
        OverlayWindow::Status status;
        status.replayOn = replay;
        status.replaySeconds = s.replaySeconds;
        status.recording = recording;
        status.finalizing = finalizing;
        status.recordingSeconds = recording ? static_cast<unsigned long long>(recording_->elapsedSeconds()) : 0;
        status.notice = notice;
        status.keyReplay = SettingsWindow::keyName(s.hotkeyReplay);
        status.keySave = SettingsWindow::keyName(s.hotkeySave);
        status.keyRecord = SettingsWindow::keyName(s.hotkeyRecord);
        status.keyOverlay = SettingsWindow::keyName(s.hotkeyOverlay);
        overlay_->setStatus(status);
    }
}

void Application::handleRecordingEvent() {
    std::wstring fatal;
    std::vector<std::pair<CapturePipeline*, std::wstring>> pipelineFatal;
    {
        std::lock_guard lock(eventMutex_);
        fatal.swap(pendingFatal_);
        pipelineFatal.swap(pendingPipelineFatal_);
    }

    // Falhas viram avisos (canto da tela e notificação do Windows), não caixas de mensagem: no meio do jogo,
    // uma caixa tiraria o foco. O resultado da gravação ("Gravação salva") vem depois, quando a finalização termina.
    if (!fatal.empty()) {
        // A gravação parou sozinha (disco): encerra com o que já foi gravado e avisa. O replay, se houver, segue.
        if (recordPipeline_) stopRecording();
        notify({L"Gravação interrompida", fatal + L" O que já foi gravado foi salvo.", Notice::Tone::Warning, sounds::Cue::Error, true});
    }

    for (const auto& [pipeline, reason] : pipelineFatal) {
        // A captura parou sozinha (tela ou janela sumiu, falha do encoder): encerra quem a usava.
        if (pipeline && recordPipeline_.get() == pipeline) {
            stopRecording();
            notify({L"Gravação interrompida", reason + L" O que já foi gravado foi salvo.", Notice::Tone::Warning, sounds::Cue::Error, true});
        }
        if (pipeline && replayPipeline_.get() == pipeline) {
            replay_->stop();
            releasePipeline(replayPipeline_, recordPipeline_);
            notify({L"O replay foi desligado", reason, Notice::Tone::Warning, sounds::Cue::Error, true});
        }
    }
    reapPipelines();

    if (!recording_->isRecording() && !recording_->isFinalizing()) {
        mainWindow_->setRecording(false);
        // Só uma vez por gravação: este evento também chega a cada clipe salvo e quando um pipeline termina,
        // e antes repetia o "Salvo: <gravação antiga>" por cima do "Clipe salvo".
        announceFinishedRecording();
    }
    updateStatus();
}

bool Application::canInstall(const Updater::Release& release) {
    return Updater::isInstalledCopy() && !release.installerUrl.empty() && !release.sha256.empty();
}

void Application::handleUpdateEvent() {
    std::vector<Updater::CheckResult> checks;
    int percent = -1;
    bool done = false;
    bool ok = false;
    std::filesystem::path installer;
    std::wstring error;
    {
        std::lock_guard lock(updateMutex_);
        checks.swap(pendingChecks_);
        percent = std::exchange(pendingPercent_, -1);
        done = std::exchange(downloadDone_, false);
        ok = downloadOk_;
        installer = downloadedFile_;
        error = downloadError_;
    }

    for (const Updater::CheckResult& check : checks) handleUpdateCheck(check);

    // Download cancelado pelo usuário (downloading_ já falso): o resultado que chega depois é ignorado.
    if (downloading_ && percent >= 0) updateWindow_->setProgress(percent);
    if (downloading_ && done) {
        downloading_ = false;
        if (ok) {
            launchInstaller(installer);
        } else {
            updateWindow_->setProgress(-1);
            updateWindow_->setStatus(L"Não foi possível baixar: " + error, true);
        }
    }
    updateStatus();
}

void Application::handleUpdateCheck(const Updater::CheckResult& result) {
    if (!result.ok) {
        // Consulta automática que falha (sem internet) fica só no log; a pedida pelo usuário avisa.
        if (result.manual) notify({L"Não foi possível procurar atualizações", result.error, Notice::Tone::Warning});
        return;
    }
    const std::wstring current = Updater::currentVersion();
    if (!Updater::isNewer(result.release.version, current)) {
        if (result.manual) notify({L"O Qlip está atualizado", L"Você já usa a versão " + current, Notice::Tone::Success});
        return;
    }
    if (downloading_) return;  // já baixando: não troca a release no meio
    availableRelease_ = result.release;
    if (!result.manual) {
        if (result.release.version == settings_.settings().skippedVersion) return;
        if (result.release.version == announcedVersion_) return;
    }
    announcedVersion_ = result.release.version;

    // Ao abrir o app (ou pedido pelo usuário), a janela aparece na tela. Com um jogo ou outro app em tela cheia
    // na frente, ou nas consultas de 6 h, vira notificação: a janela tiraria o foco do jogo. Clicar nela abre a janela.
    QUERY_USER_NOTIFICATION_STATE state{};
    const bool userAvailable = FAILED(SHQueryUserNotificationState(&state)) || state == QUNS_ACCEPTS_NOTIFICATIONS ||
                               state == QUNS_QUIET_TIME;
    if (result.manual || (result.startup && userAvailable)) {
        showUpdateWindow(true);
    } else {
        Notice notice{L"Atualização disponível", L"Qlip " + result.release.version + L"  ·  clique para ver as novidades",
                      Notice::Tone::Info, sounds::Cue::None, true};
        notice.openUpdate = true;
        notify(std::move(notice));
    }
}

void Application::showUpdateWindow(bool activate) {
    if (!availableRelease_ || !updateWindow_) return;
    if (downloading_) return;  // a janela já está aberta mostrando o download
    const Updater::Release& release = *availableRelease_;
    updateWindow_->open(release.version, Updater::currentVersion(), release.notes, canInstall(release), activate);
}

void Application::startUpdate() {
    if (!availableRelease_ || downloading_) return;
    // Fechar o app no meio de uma gravação a finalizaria antes da hora: o usuário decide quando parar.
    if (recording_->isRecording() || recording_->isFinalizing()) {
        updateWindow_->setStatus(L"Pare a gravação (" + SettingsWindow::keyName(settings_.settings().hotkeyRecord) +
                                     L") antes de atualizar.",
                                 true);
        return;
    }
    const Updater::Release& release = *availableRelease_;
    if (!canInstall(release)) {
        // Versão portátil (ou release sem instalador): a página da release, já validada pelo Updater.
        ShellExecuteW(nullptr, L"open", release.pageUrl.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
        updateWindow_->close();
        return;
    }
    downloading_ = true;
    updateWindow_->setProgress(0);
    updater_->download(release);
}

void Application::launchInstaller(const std::filesystem::path& installer) {
    updateWindow_->setStatus(L"Instalando…  o Qlip fecha e abre de novo sozinho.", false);
    // Instalação silenciosa (só a barra de progresso do instalador). Ele espera o Qlip fechar e, no fim,
    // o reabre com --background --updated (installer/Qlip.iss).
    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof(info);
    info.fMask = SEE_MASK_NOASYNC;
    info.lpVerb = L"open";
    info.lpFile = installer.c_str();
    info.lpParameters = L"/SILENT /SUPPRESSMSGBOXES /NORESTART";
    info.nShow = SW_SHOWNORMAL;
    if (!ShellExecuteExW(&info)) {
        QLOG_ERROR(L"Não foi possível abrir o instalador da atualização: " + installer.wstring());
        updateWindow_->setStatus(L"Não foi possível abrir o instalador. Tente de novo ou baixe pelo site.", true);
        return;
    }
    QLOG_INFO(L"Instalador da atualização aberto; o Qlip fecha para ele instalar.");
    requestExit();
}
