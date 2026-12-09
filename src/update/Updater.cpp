#include "update/Updater.h"

#include <algorithm>
#include <atomic>
#include <cwctype>
#include <fstream>
#include <mutex>
#include <optional>
#include <sstream>
#include <vector>

#include <windows.h>
#include <bcrypt.h>
#include <winhttp.h>
#include <nlohmann/json.hpp>

#include "utils/Logger.h"
#include "utils/Text.h"
#include "version.h"

namespace {

constexpr wchar_t kApiUrl[] = L"https://api.github.com/repos/PQueirozDev/Qlip/releases/latest";
// Só aceita links do próprio repositório (o download redireciona para a CDN do GitHub, também em HTTPS).
constexpr wchar_t kReleasesPrefix[] = L"https://github.com/PQueirozDev/Qlip/releases/";
constexpr wchar_t kDownloadPrefix[] = L"https://github.com/PQueirozDev/Qlip/releases/download/";
constexpr char kInstallerName[] = "Qlip-Setup.exe";
// Chave que o instalador (Inno Setup, AppId do installer/Qlip.iss) grava ao instalar.
constexpr wchar_t kUninstallKey[] =
    L"Software\\Microsoft\\Windows\\CurrentVersion\\Uninstall\\{6F1C4E2A-9B7D-4C38-A5E1-2D8F0B9C7A41}_is1";

constexpr uint64_t kMaxApiBytes = 2ull * 1024 * 1024;
constexpr uint64_t kMaxInstallerBytes = 256ull * 1024 * 1024;
constexpr uint64_t kIntervalMs = 6ull * 60 * 60 * 1000;

class InternetHandle {
public:
    explicit InternetHandle(HINTERNET handle) : handle_(handle) {}
    ~InternetHandle() {
        if (handle_) WinHttpCloseHandle(handle_);
    }
    InternetHandle(const InternetHandle&) = delete;
    InternetHandle& operator=(const InternetHandle&) = delete;
    HINTERNET get() const { return handle_; }
    explicit operator bool() const { return handle_ != nullptr; }

private:
    HINTERNET handle_;
};

std::wstring networkError(const wchar_t* what) {
    const DWORD code = GetLastError();
    switch (code) {
        case ERROR_WINHTTP_NAME_NOT_RESOLVED:
        case ERROR_WINHTTP_CANNOT_CONNECT:
            return L"sem conexão com o GitHub (verifique a internet).";
        case ERROR_WINHTTP_TIMEOUT:
            return L"o GitHub demorou demais para responder.";
        default:
            return std::wstring(what) + L" (erro " + std::to_wstring(code) + L").";
    }
}

// GET em HTTPS. sink recebe os dados em blocos (false = parar). progress(recebido, total; total 0 = desconhecido).
bool httpGet(const std::wstring& url, const wchar_t* headers, uint64_t maxBytes,
             const std::function<bool(const uint8_t*, size_t)>& sink,
             const std::function<void(uint64_t, uint64_t)>& progress, std::wstring* error) {
    auto fail = [error](const std::wstring& message) {
        if (error) *error = message;
        return false;
    };

    std::wstring host(256, L'\0');
    std::wstring path(2048, L'\0');
    std::wstring extra(2048, L'\0');
    URL_COMPONENTS parts{};
    parts.dwStructSize = sizeof(parts);
    parts.lpszHostName = host.data();
    parts.dwHostNameLength = static_cast<DWORD>(host.size());
    parts.lpszUrlPath = path.data();
    parts.dwUrlPathLength = static_cast<DWORD>(path.size());
    parts.lpszExtraInfo = extra.data();
    parts.dwExtraInfoLength = static_cast<DWORD>(extra.size());
    if (!WinHttpCrackUrl(url.c_str(), 0, 0, &parts) || parts.nScheme != INTERNET_SCHEME_HTTPS) {
        return fail(L"endereço de atualização inválido.");
    }
    host.resize(parts.dwHostNameLength);
    path.resize(parts.dwUrlPathLength);
    extra.resize(parts.dwExtraInfoLength);
    const std::wstring object = path + extra;

    const std::wstring agent = L"Qlip/" + Updater::currentVersion();
    InternetHandle session(WinHttpOpen(agent.c_str(), WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY, WINHTTP_NO_PROXY_NAME,
                                       WINHTTP_NO_PROXY_BYPASS, 0));
    if (!session) return fail(networkError(L"falha ao iniciar a conexão"));
    // Conectar, enviar e esperar resposta com limite: uma rede travada não prende a thread por minutos.
    WinHttpSetTimeouts(session.get(), 10000, 10000, 15000, 20000);
    DWORD protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;
#ifdef WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3
    protocols |= WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_3;
#endif
    if (!WinHttpSetOption(session.get(), WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols))) {
        protocols = WINHTTP_FLAG_SECURE_PROTOCOL_TLS1_2;  // Windows 10 sem TLS 1.3 no WinHTTP
        WinHttpSetOption(session.get(), WINHTTP_OPTION_SECURE_PROTOCOLS, &protocols, sizeof(protocols));
    }

    InternetHandle connection(WinHttpConnect(session.get(), host.c_str(), parts.nPort, 0));
    if (!connection) return fail(networkError(L"falha ao conectar"));
    // Certificado validado pelo Windows (padrão do WinHTTP); redirecionamentos HTTPS → HTTPS são seguidos.
    InternetHandle request(WinHttpOpenRequest(connection.get(), L"GET", object.c_str(), nullptr, WINHTTP_NO_REFERER,
                                              WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE));
    if (!request) return fail(networkError(L"falha ao preparar o pedido"));
    if (!WinHttpSendRequest(request.get(), headers, static_cast<DWORD>(-1L), WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(request.get(), nullptr)) {
        return fail(networkError(L"falha na conexão"));
    }

    DWORD status = 0;
    DWORD size = sizeof(status);
    WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER, WINHTTP_HEADER_NAME_BY_INDEX,
                        &status, &size, WINHTTP_NO_HEADER_INDEX);
    if (status == 403 || status == 429) return fail(L"o GitHub limitou as consultas; tente de novo mais tarde.");
    if (status == 404) return fail(L"nenhuma versão publicada encontrada.");
    if (status != 200) return fail(L"o GitHub respondeu com o código " + std::to_wstring(status) + L".");

    uint64_t total = 0;
    wchar_t lengthText[32]{};
    DWORD lengthSize = sizeof(lengthText);
    if (WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_CONTENT_LENGTH, WINHTTP_HEADER_NAME_BY_INDEX, lengthText, &lengthSize,
                            WINHTTP_NO_HEADER_INDEX)) {
        total = _wcstoui64(lengthText, nullptr, 10);
    }
    if (total > maxBytes) return fail(L"arquivo maior que o esperado.");

    std::vector<uint8_t> buffer(64 * 1024);
    uint64_t received = 0;
    for (;;) {
        DWORD read = 0;
        if (!WinHttpReadData(request.get(), buffer.data(), static_cast<DWORD>(buffer.size()), &read)) {
            return fail(networkError(L"a conexão caiu durante o download"));
        }
        if (read == 0) break;
        received += read;
        if (received > maxBytes) return fail(L"arquivo maior que o esperado.");
        if (!sink(buffer.data(), read)) return fail(L"cancelado.");
        if (progress) progress(received, total);
    }
    if (total != 0 && received != total) return fail(L"o download veio incompleto.");
    return true;
}

std::string jsonString(const nlohmann::json& object, const char* key) {
    const auto found = object.find(key);
    return found != object.end() && found->is_string() ? found->get<std::string>() : std::string{};
}

bool startsWith(const std::wstring& text, const std::wstring& prefix) {
    return text.size() >= prefix.size() && text.compare(0, prefix.size(), prefix) == 0;
}

std::vector<unsigned> versionParts(const std::wstring& version) {
    std::vector<unsigned> parts;
    size_t i = (!version.empty() && (version[0] == L'v' || version[0] == L'V')) ? 1 : 0;
    while (i < version.size() && std::iswdigit(version[i])) {
        unsigned value = 0;
        while (i < version.size() && std::iswdigit(version[i])) value = value * 10 + static_cast<unsigned>(version[i++] - L'0');
        parts.push_back(value);
        if (i < version.size() && version[i] == L'.') ++i;
        else break;
    }
    return parts;
}

// Markdown da release em texto simples para a janela (títulos, negrito e listas).
std::wstring plainNotes(const std::wstring& markdown) {
    std::wstringstream in(markdown);
    std::wstring line;
    std::wstring out;
    while (std::getline(in, line)) {
        if (!line.empty() && line.back() == L'\r') line.pop_back();
        size_t start = line.find_first_not_of(L" \t");
        if (start == std::wstring::npos) {
            // Linha em branco vira um só espaço entre parágrafos.
            const bool blankAlready = out.size() >= 4 && out.compare(out.size() - 4, 4, L"\r\n\r\n") == 0;
            if (!out.empty() && !blankAlready) out += L"\r\n";
            continue;
        }
        std::wstring text = line.substr(start);
        while (!text.empty() && text[0] == L'#') text.erase(0, 1);
        if (text.rfind(L"- ", 0) == 0 || text.rfind(L"* ", 0) == 0) text = L"•  " + text.substr(2);
        for (const wchar_t* token : {L"**", L"__", L"`"}) {
            for (size_t at = text.find(token); at != std::wstring::npos; at = text.find(token)) text.erase(at, wcslen(token));
        }
        start = text.find_first_not_of(L' ');
        out += (start == std::wstring::npos ? L"" : text.substr(start)) + L"\r\n";
        if (out.size() > 6000) {
            out += L"…\r\n";
            break;
        }
    }
    return out;
}

bool fetchLatest(Updater::Release& release, std::wstring* error) {
    std::string body;
    const bool ok = httpGet(
        kApiUrl, L"Accept: application/vnd.github+json\r\nX-GitHub-Api-Version: 2022-11-28\r\n", kMaxApiBytes,
        [&body](const uint8_t* data, size_t size) {
            body.append(reinterpret_cast<const char*>(data), size);
            return true;
        },
        nullptr, error);
    if (!ok) return false;

    const auto json = nlohmann::json::parse(body, nullptr, false);
    if (json.is_discarded() || !json.is_object()) {
        if (error) *error = L"resposta inválida do GitHub.";
        return false;
    }
    const std::wstring tag = fromUtf8(jsonString(json, "tag_name"));
    if (versionParts(tag).empty()) {
        if (error) *error = L"versão publicada sem número reconhecível.";
        return false;
    }
    release = Updater::Release{};
    release.version = tag[0] == L'v' || tag[0] == L'V' ? tag.substr(1) : tag;
    release.pageUrl = fromUtf8(jsonString(json, "html_url"));
    if (!startsWith(release.pageUrl, kReleasesPrefix)) release.pageUrl = std::wstring(kReleasesPrefix) + L"latest";
    release.notes = plainNotes(fromUtf8(jsonString(json, "body")));

    const auto assets = json.find("assets");
    if (assets != json.end() && assets->is_array()) {
        for (const auto& asset : *assets) {
            if (!asset.is_object() || jsonString(asset, "name") != kInstallerName) continue;
            const std::wstring url = fromUtf8(jsonString(asset, "browser_download_url"));
            const std::string digest = jsonString(asset, "digest");  // "sha256:<hex>"
            if (!startsWith(url, std::wstring(kDownloadPrefix) + tag + L"/") || digest.rfind("sha256:", 0) != 0) break;
            std::wstring hash = fromUtf8(digest.substr(7));
            std::transform(hash.begin(), hash.end(), hash.begin(), [](wchar_t c) { return static_cast<wchar_t>(std::towlower(c)); });
            if (hash.size() != 64 || hash.find_first_not_of(L"0123456789abcdef") != std::wstring::npos) break;
            release.installerUrl = url;
            release.sha256 = hash;
            const auto size = asset.find("size");
            if (size != asset.end() && size->is_number_unsigned()) release.installerBytes = size->get<uint64_t>();
            break;
        }
    }
    return true;
}

class Sha256 {
public:
    Sha256() {
        if (BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&algorithm_, BCRYPT_SHA256_ALGORITHM, nullptr, 0))) {
            if (!BCRYPT_SUCCESS(BCryptCreateHash(algorithm_, &hash_, nullptr, 0, nullptr, 0, 0))) hash_ = nullptr;
        }
    }
    ~Sha256() {
        if (hash_) BCryptDestroyHash(hash_);
        if (algorithm_) BCryptCloseAlgorithmProvider(algorithm_, 0);
    }
    Sha256(const Sha256&) = delete;
    Sha256& operator=(const Sha256&) = delete;

    bool ok() const { return hash_ != nullptr; }
    void update(const uint8_t* data, size_t size) {
        BCryptHashData(hash_, const_cast<PUCHAR>(data), static_cast<ULONG>(size), 0);
    }
    std::wstring hex() {
        uint8_t digest[32]{};
        if (!BCRYPT_SUCCESS(BCryptFinishHash(hash_, digest, sizeof(digest), 0))) return {};
        static constexpr wchar_t kDigits[] = L"0123456789abcdef";
        std::wstring out;
        for (uint8_t byte : digest) {
            out += kDigits[byte >> 4];
            out += kDigits[byte & 0xF];
        }
        return out;
    }

private:
    BCRYPT_ALG_HANDLE algorithm_ = nullptr;
    BCRYPT_HASH_HANDLE hash_ = nullptr;
};

std::filesystem::path updateFolder() {
    wchar_t temp[MAX_PATH + 1]{};
    const DWORD length = GetTempPathW(MAX_PATH + 1, temp);
    return std::filesystem::path(length ? std::wstring(temp, length) : L".") / L"Qlip-Update";
}

}  // namespace

struct Updater::Shared {
    std::mutex mutex;
    bool stopped = false;
    Callbacks callbacks;
    std::optional<Release> pendingDownload;
    HANDLE wake = CreateEventW(nullptr, FALSE, FALSE, nullptr);
    std::atomic<bool> automatic{false};
    std::atomic<bool> manual{false};
    std::atomic<bool> cancel{false};

    ~Shared() {
        if (wake) CloseHandle(wake);
    }
    bool isStopped() {
        std::lock_guard lock(mutex);
        return stopped;
    }
    // Chama um callback só enquanto o Updater existe (o destrutor marca stopped sob o mesmo mutex).
    template <typename F>
    void call(F&& f) {
        std::lock_guard lock(mutex);
        if (!stopped) f(callbacks);
    }
};

Updater::Updater(Callbacks callbacks) : shared_(std::make_shared<Shared>()) {
    shared_->callbacks = std::move(callbacks);
    // Instaladores de atualizações anteriores: já usados (o arquivo em uso agora, se houver, fica).
    try {
        std::error_code ec;
        for (const auto& entry : std::filesystem::directory_iterator(updateFolder(), ec)) std::filesystem::remove(entry.path(), ec);
    } catch (const std::filesystem::filesystem_error&) {
        // Limpeza é só conveniência: um arquivo preso não impede nada.
    }
    thread_ = std::thread(&Updater::run, shared_);
}

Updater::~Updater() {
    {
        std::lock_guard lock(shared_->mutex);
        shared_->stopped = true;
    }
    shared_->cancel = true;
    SetEvent(shared_->wake);
    if (thread_.joinable()) {
        // Pedido de rede em andamento não segura o encerramento: a thread termina sozinha depois (sem callbacks).
        if (WaitForSingleObject(thread_.native_handle(), 2000) == WAIT_OBJECT_0) {
            thread_.join();
        } else {
            thread_.detach();
        }
    }
}

void Updater::setAutomatic(bool enabled) {
    shared_->automatic = enabled;
    SetEvent(shared_->wake);
}

void Updater::checkNow() {
    shared_->manual = true;
    SetEvent(shared_->wake);
}

void Updater::download(const Release& release) {
    {
        std::lock_guard lock(shared_->mutex);
        shared_->pendingDownload = release;
    }
    shared_->cancel = false;
    SetEvent(shared_->wake);
}

void Updater::cancelDownload() {
    shared_->cancel = true;
}

std::wstring Updater::currentVersion() {
    return fromUtf8(QLIP_VERSION_STR);
}

bool Updater::isNewer(const std::wstring& candidate, const std::wstring& current) {
    std::vector<unsigned> a = versionParts(candidate);
    std::vector<unsigned> b = versionParts(current);
    if (a.empty()) return false;
    const size_t length = std::max(a.size(), b.size());
    a.resize(length, 0);
    b.resize(length, 0);
    return a > b;
}

bool Updater::isInstalledCopy() {
    wchar_t location[MAX_PATH * 2]{};
    DWORD size = sizeof(location);
    if (RegGetValueW(HKEY_CURRENT_USER, kUninstallKey, L"InstallLocation", RRF_RT_REG_SZ, nullptr, location, &size) != ERROR_SUCCESS) {
        return false;
    }
    std::wstring exe(32768, L'\0');
    const DWORD length = GetModuleFileNameW(nullptr, exe.data(), static_cast<DWORD>(exe.size()));
    if (length == 0 || length >= exe.size()) return false;
    exe.resize(length);
    std::error_code ec;
    return std::filesystem::equivalent(std::filesystem::path(exe).parent_path(), std::filesystem::path(location), ec);
}

void Updater::run(std::shared_ptr<Shared> shared) {
    uint64_t nextAutomatic = 0;  // 0 = assim que a consulta automática for ligada
    int failures = 0;
    bool startupPending = true;

    while (!shared->isStopped()) {
        std::optional<Release> pending;
        {
            std::lock_guard lock(shared->mutex);
            pending.swap(shared->pendingDownload);
        }
        if (pending) {
            std::error_code ec;
            const std::filesystem::path folder = updateFolder();
            std::filesystem::create_directories(folder, ec);
            const std::filesystem::path target = folder / (L"Qlip-Setup-" + pending->version + L".exe");
            std::filesystem::path partial = target;
            partial += L".part";

            std::wstring error;
            bool ok = false;
            {
                Sha256 hash;
                std::ofstream out(partial, std::ios::binary | std::ios::trunc);
                if (!hash.ok() || !out) {
                    error = L"não foi possível criar o arquivo temporário.";
                } else {
                    int lastPercent = -1;
                    ok = httpGet(
                        pending->installerUrl, L"Accept: application/octet-stream\r\n", kMaxInstallerBytes,
                        [&](const uint8_t* data, size_t size) {
                            out.write(reinterpret_cast<const char*>(data), static_cast<std::streamsize>(size));
                            hash.update(data, size);
                            return out.good() && !shared->cancel;
                        },
                        [&](uint64_t received, uint64_t total) {
                            const uint64_t expected = total ? total : pending->installerBytes;
                            const int percent = expected ? static_cast<int>(std::min<uint64_t>(100, received * 100 / expected)) : 0;
                            if (percent == lastPercent) return;
                            lastPercent = percent;
                            shared->call([percent](Callbacks& c) {
                                if (c.onProgress) c.onProgress(percent);
                            });
                        },
                        &error);
                    out.close();
                    if (ok && out.fail()) {
                        ok = false;
                        error = L"não foi possível gravar o instalador (disco cheio?).";
                    }
                    // O hash da API garante que o arquivo é exatamente o publicado na release.
                    if (ok && hash.hex() != pending->sha256) {
                        ok = false;
                        error = L"o arquivo baixado não confere com o publicado (hash diferente).";
                    }
                }
            }
            if (ok) {
                std::filesystem::remove(target, ec);
                std::filesystem::rename(partial, target, ec);
                if (ec) {
                    ok = false;
                    error = L"não foi possível preparar o instalador.";
                }
            }
            if (!ok) std::filesystem::remove(partial, ec);
            if (ok) {
                QLOG_INFO(L"Atualização " + pending->version + L" baixada e conferida: " + target.wstring());
            } else {
                QLOG_WARN(L"Falha ao baixar a atualização " + pending->version + L": " + error);
            }
            shared->call([&](Callbacks& c) {
                if (c.onDownloaded) c.onDownloaded(ok, target, error);
            });
            continue;
        }

        const bool manual = shared->manual.exchange(false);
        const bool automatic = shared->automatic;
        const uint64_t now = GetTickCount64();
        const bool due = automatic && now >= nextAutomatic;
        if (manual || due) {
            CheckResult result;
            result.manual = manual;
            result.ok = fetchLatest(result.release, &result.error);
            if (result.ok) {
                QLOG_INFO(L"Última versão publicada: " + result.release.version + L" (esta é a " + currentVersion() + L").");
            } else {
                QLOG_WARN(L"Não foi possível procurar atualizações: " + result.error);
            }
            if (due) {
                result.startup = startupPending && result.ok;
                if (result.ok) startupPending = false;
                // Sem rede ao ligar o PC é comum: tenta de novo logo, espaçando para não insistir no GitHub.
                failures = result.ok ? 0 : failures + 1;
                static constexpr uint64_t kRetryMs[] = {60ull * 1000, 5ull * 60 * 1000, 30ull * 60 * 1000};
                nextAutomatic = now + (failures == 0 || failures > 3 ? kIntervalMs : kRetryMs[failures - 1]);
            } else if (result.ok && automatic) {
                nextAutomatic = now + kIntervalMs;
            }
            shared->call([&](Callbacks& c) {
                if (c.onChecked) c.onChecked(result);
            });
            continue;
        }

        const DWORD wait = automatic ? static_cast<DWORD>(std::min<uint64_t>(nextAutomatic - now, kIntervalMs)) : INFINITE;
        WaitForSingleObject(shared->wake, wait);
    }
}
