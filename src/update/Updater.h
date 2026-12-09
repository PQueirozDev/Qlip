#pragma once

#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <thread>

// Atualização pelo GitHub Releases (PQueirozDev/Qlip): consulta a última versão ao abrir o app e a cada 6 h,
// baixa o Qlip-Setup.exe e confere o SHA-256 informado pela API antes de entregá-lo para instalar.
// Só fala com o GitHub (api.github.com e o download da release); nenhum dado do usuário é enviado.
// Tudo roda numa thread própria; os callbacks vêm dessa thread e devem só guardar o resultado e avisar a UI.
class Updater {
public:
    // Argumento com que o instalador reabre o Qlip depois de uma atualização silenciosa.
    static constexpr wchar_t kUpdatedArg[] = L"--updated";

    struct Release {
        std::wstring version;       // ex.: "0.5.0" (sem o "v" da tag)
        std::wstring pageUrl;       // página da release no GitHub
        std::wstring installerUrl;  // Qlip-Setup.exe (vazio se a release não tem instalador)
        std::wstring sha256;        // hash do instalador, em hexadecimal minúsculo
        uint64_t installerBytes = 0;
        std::wstring notes;         // novidades, em texto simples
    };

    struct CheckResult {
        bool ok = false;
        bool manual = false;   // pedida pelo usuário (menu da bandeja)
        bool startup = false;  // primeira consulta automática bem-sucedida desde que o app abriu
        Release release;
        std::wstring error;
    };

    struct Callbacks {
        std::function<void(const CheckResult&)> onChecked;
        std::function<void(int percent)> onProgress;
        std::function<void(bool ok, const std::filesystem::path& installer, const std::wstring& error)> onDownloaded;
    };

    explicit Updater(Callbacks callbacks);
    // Para de chamar os callbacks; se a rede travar a thread, ela é solta em vez de segurar o encerramento.
    ~Updater();

    // Consulta automática: logo ao ligar e depois a cada 6 h (falhas tentam de novo em 1 min).
    void setAutomatic(bool enabled);
    void checkNow();
    // Baixa o instalador da release para a pasta temporária. Resultado em onDownloaded.
    void download(const Release& release);
    void cancelDownload();

    static std::wstring currentVersion();
    // Compara versões numéricas (0.10.0 > 0.9.0); o "v" inicial é ignorado.
    static bool isNewer(const std::wstring& candidate, const std::wstring& current);
    // true se este exe é a cópia do instalador (senão é a versão portátil, que se atualiza pelo site).
    static bool isInstalledCopy();

private:
    struct Shared;
    static void run(std::shared_ptr<Shared> shared);

    std::shared_ptr<Shared> shared_;
    std::thread thread_;
};
