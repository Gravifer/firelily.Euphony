#ifndef NOMINMAX
#define NOMINMAX
#endif
#include "model_download.h"

#include "common/win_util.h"

#include <windows.h>
#include <bcrypt.h>
#include <winhttp.h>

#include <algorithm>
#include <array>
#include <fstream>
#include <iomanip>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {
using nlohmann::json;

class WinHandle {
public:
    explicit WinHandle(HINTERNET value = nullptr) : value_(value) {}
    ~WinHandle() { if (value_) WinHttpCloseHandle(value_); }
    WinHandle(const WinHandle&) = delete;
    WinHandle& operator=(const WinHandle&) = delete;
    HINTERNET get() const { return value_; }
    explicit operator bool() const { return value_ != nullptr; }
private:
    HINTERNET value_;
};

class HashHandle {
public:
    HashHandle() {
        if (!BCRYPT_SUCCESS(BCryptOpenAlgorithmProvider(&algorithm_, BCRYPT_SHA256_ALGORITHM, nullptr, 0)))
            throw std::runtime_error("Cannot initialize SHA-256");
        DWORD size = 0;
        if (!BCRYPT_SUCCESS(BCryptGetProperty(algorithm_, BCRYPT_OBJECT_LENGTH,
                reinterpret_cast<PUCHAR>(&object_size_), sizeof(object_size_), &size, 0)))
            throw std::runtime_error("Cannot query SHA-256 state size");
        object_.resize(object_size_);
        if (!BCRYPT_SUCCESS(BCryptCreateHash(algorithm_, &hash_, object_.data(), object_size_, nullptr, 0, 0)))
            throw std::runtime_error("Cannot create SHA-256 state");
    }
    ~HashHandle() {
        if (hash_) BCryptDestroyHash(hash_);
        if (algorithm_) BCryptCloseAlgorithmProvider(algorithm_, 0);
    }
    void add(const void* data, size_t size) {
        if (size && !BCRYPT_SUCCESS(BCryptHashData(hash_, static_cast<PUCHAR>(const_cast<void*>(data)),
                static_cast<ULONG>(size), 0))) throw std::runtime_error("Cannot calculate SHA-256");
    }
    std::string finish() {
        std::array<unsigned char, 32> digest{};
        if (!BCRYPT_SUCCESS(BCryptFinishHash(hash_, digest.data(), static_cast<ULONG>(digest.size()), 0)))
            throw std::runtime_error("Cannot finish SHA-256");
        std::ostringstream result;
        result << std::hex;
        for (const auto byte : digest) result << std::setw(2) << std::setfill('0') << static_cast<unsigned>(byte);
        return result.str();
    }
private:
    BCRYPT_ALG_HANDLE algorithm_ = nullptr;
    BCRYPT_HASH_HANDLE hash_ = nullptr;
    ULONG object_size_ = 0;
    std::vector<unsigned char> object_;
};

std::wstring quote(const std::filesystem::path& value) {
    const auto text = value.wstring();
    std::wstring result = L"\"";
    for (const auto character : text) {
        if (character == L'\"') result += L"\\\"";
        else result += character;
    }
    result += L"\"";
    return result;
}

std::wstring system_tar() {
    wchar_t directory[MAX_PATH]{};
    const auto size = GetSystemDirectoryW(directory, static_cast<UINT>(std::size(directory)));
    if (!size || size >= std::size(directory)) throw std::runtime_error("Cannot locate the Windows system directory");
    const auto tar = std::filesystem::path(directory) / L"tar.exe";
    if (!std::filesystem::is_regular_file(tar)) throw std::runtime_error("Windows tar.exe is unavailable");
    return tar.wstring();
}

void extract_archive(const std::filesystem::path& archive, const std::filesystem::path& destination) {
    std::filesystem::create_directories(destination);
    std::wstring command = quote(system_tar()) + L" -xf " + quote(archive) + L" -C " + quote(destination);
    std::vector<wchar_t> mutable_command(command.begin(), command.end());
    mutable_command.push_back(L'\0');
    STARTUPINFOW startup{sizeof(startup)};
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(nullptr, mutable_command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
            nullptr, nullptr, &startup, &process))
        throw std::runtime_error("Cannot start Windows tar.exe");
    CloseHandle(process.hThread);
    const auto wait = WaitForSingleObject(process.hProcess, 10 * 60 * 1000);
    DWORD exit_code = 0;
    if (wait == WAIT_OBJECT_0) GetExitCodeProcess(process.hProcess, &exit_code);
    CloseHandle(process.hProcess);
    if (wait != WAIT_OBJECT_0) throw std::runtime_error("Windows tar.exe timed out");
    if (exit_code != 0) throw std::runtime_error("Windows tar.exe could not extract the model package");
}

std::string replace_all(std::string value, const std::string& needle, const std::string& replacement) {
    size_t position = 0;
    while ((position = value.find(needle, position)) != std::string::npos) {
        value.replace(position, needle.size(), replacement);
        position += replacement.size();
    }
    return value;
}

std::string source_url(const json& source, const json& lock, const json& package) {
    auto base = source.at("base_url").get<std::string>();
    base = replace_all(std::move(base), "{repository}", lock.at("repository").get<std::string>());
    const auto revision = source.value("revision", lock.at("revision").get<std::string>());
    base = replace_all(std::move(base), "{revision}", revision);
    return base + "/" + package.at("path").get<std::string>();
}

std::string sha256_file(const std::filesystem::path& file) {
    std::ifstream input(file, std::ios::binary);
    if (!input) throw std::runtime_error("Cannot open extracted model file");
    HashHandle hash;
    std::vector<char> buffer(1 << 20);
    while (input) {
        input.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
        const auto count = input.gcount();
        if (count > 0) hash.add(buffer.data(), static_cast<size_t>(count));
    }
    if (!input.eof()) throw std::runtime_error("Cannot read extracted model file");
    return hash.finish();
}

void validate_package(const std::filesystem::path& root, const json& manifest, const std::string& kind) {
    if (manifest.value("kind", "") != kind) throw std::runtime_error("The downloaded package has an unexpected manifest kind");
    if (!manifest.contains("files") || !manifest.at("files").is_array()) throw std::runtime_error("The downloaded package has no file manifest");
    for (const auto& entry : manifest.at("files")) {
        const auto relative = std::filesystem::path(euphony::wide(entry.at("path").get<std::string>()));
        if (relative.is_absolute() || relative.lexically_normal() != relative) throw std::runtime_error("The downloaded package contains an unsafe path");
        const auto file = (root / relative).lexically_normal();
        if (!std::filesystem::is_regular_file(file)) throw std::runtime_error("The downloaded package is missing " + entry.at("path").get<std::string>());
        if (std::filesystem::file_size(file) != entry.at("size").get<uint64_t>()) throw std::runtime_error("The downloaded package has a size mismatch");
        if (sha256_file(file) != entry.at("sha256").get<std::string>()) throw std::runtime_error("The downloaded package has a SHA-256 mismatch");
    }
}

json read_manifest(const std::filesystem::path& directory, const std::string& kind) {
    const auto path = directory / L"manifest.json";
    std::ifstream input(path, std::ios::binary);
    if (!input) throw std::runtime_error("The downloaded package has no manifest.json");
    json manifest;
    input >> manifest;
    validate_package(directory, manifest, kind);
    return manifest;
}

void download_file(const std::string& url, const std::filesystem::path& output, uint64_t expected_size,
    const std::string& expected_sha256, const std::string& package, const std::string& source,
    const euphony::ModelDownloadProgress& progress) {
    const auto wide_url = euphony::wide(url);
    URL_COMPONENTSW components{};
    components.dwStructSize = sizeof(components);
    components.dwSchemeLength = static_cast<DWORD>(-1);
    components.dwHostNameLength = static_cast<DWORD>(-1);
    components.dwUrlPathLength = static_cast<DWORD>(-1);
    components.dwExtraInfoLength = static_cast<DWORD>(-1);
    if (!WinHttpCrackUrl(wide_url.c_str(), 0, 0, &components)) throw std::runtime_error("Invalid model download URL");
    const std::wstring host(components.lpszHostName, components.dwHostNameLength);
    std::wstring path(components.lpszUrlPath, components.dwUrlPathLength);
    if (components.dwExtraInfoLength) path.append(components.lpszExtraInfo, components.dwExtraInfoLength);
    WinHandle session(WinHttpOpen(L"Euphony model setup/0.3.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
        WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    if (!session) throw std::runtime_error("Cannot initialize Windows HTTP");
    WinHttpSetTimeouts(session.get(), 30000, 30000, 30000, 120000);
    WinHandle connection(WinHttpConnect(session.get(), host.c_str(), components.nScheme == INTERNET_SCHEME_HTTPS ? INTERNET_DEFAULT_HTTPS_PORT : INTERNET_DEFAULT_HTTP_PORT, 0));
    if (!connection) throw std::runtime_error("Cannot connect to the model source");
    const DWORD flags = components.nScheme == INTERNET_SCHEME_HTTPS ? WINHTTP_FLAG_SECURE : 0;
    WinHandle request(WinHttpOpenRequest(connection.get(), L"GET", path.c_str(), nullptr,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, flags));
    if (!request) throw std::runtime_error("Cannot create the model download request");
    if (!WinHttpSendRequest(request.get(), WINHTTP_NO_ADDITIONAL_HEADERS, 0,
            WINHTTP_NO_REQUEST_DATA, 0, 0, 0) || !WinHttpReceiveResponse(request.get(), nullptr))
        throw std::runtime_error("The model source did not respond");
    DWORD status = 0, status_size = sizeof(status);
    if (!WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
            WINHTTP_HEADER_NAME_BY_INDEX, &status, &status_size, WINHTTP_NO_HEADER_INDEX) || status < 200 || status >= 300)
        throw std::runtime_error("The model source returned HTTP " + std::to_string(status));

    std::ofstream output_stream(output, std::ios::binary | std::ios::trunc);
    if (!output_stream) throw std::runtime_error("Cannot create the temporary model archive");
    HashHandle hash;
    std::vector<char> buffer(1 << 20);
    uint64_t received = 0;
    uint64_t last_report = 0;
    while (true) {
        DWORD available = 0;
        if (!WinHttpQueryDataAvailable(request.get(), &available)) throw std::runtime_error("The model download was interrupted");
        if (!available) break;
        while (available) {
            DWORD read = 0;
            const DWORD amount = std::min<DWORD>(available, static_cast<DWORD>(buffer.size()));
            if (!WinHttpReadData(request.get(), buffer.data(), amount, &read) || !read)
                throw std::runtime_error("The model download was interrupted");
            received += read;
            if (received > expected_size) throw std::runtime_error("The model source returned an oversized archive");
            output_stream.write(buffer.data(), read);
            if (!output_stream) throw std::runtime_error("Cannot write the temporary model archive");
            hash.add(buffer.data(), read);
            available -= read;
            if (progress && (received - last_report >= (1u << 20) || received == expected_size)) {
                progress({{"phase", "download"}, {"package", package}, {"source", source},
                    {"received", received}, {"total", expected_size}});
                last_report = received;
            }
        }
    }
    output_stream.close();
    if (received != expected_size || hash.finish() != expected_sha256)
        throw std::runtime_error("The model archive failed its size or SHA-256 check");
}

struct DownloadedPackage { std::filesystem::path archive; std::string source; };

DownloadedPackage download_with_fallback(const json& lock, const json& package, const std::string& package_id,
    const std::filesystem::path& downloads, const euphony::ModelDownloadProgress& progress) {
    std::vector<std::string> failures;
    for (const auto& source : lock.at("download_sources")) {
        const auto source_id = source.at("id").get<std::string>();
        const auto label = source.value("label", source_id);
        const auto partial = downloads / (package_id + ".zip.partial");
        std::error_code ignored;
        std::filesystem::remove(partial, ignored);
        try {
            download_file(source_url(source, lock, package), partial, package.at("size").get<uint64_t>(),
                package.at("sha256").get<std::string>(), package_id, label, progress);
            const auto archive = downloads / (package_id + ".zip");
            std::filesystem::remove(archive, ignored);
            std::filesystem::rename(partial, archive);
            return {archive, label};
        } catch (const std::exception& error) {
            failures.push_back(label + ": " + error.what());
            std::filesystem::remove(partial, ignored);
        }
    }
    std::ostringstream message;
    message << "无法下载" << package_id << "包";
    for (const auto& failure : failures) message << "\n" << failure;
    throw std::runtime_error(message.str());
}

std::string unique_suffix() {
    return std::to_string(GetTickCount64()) + "-" + std::to_string(GetCurrentProcessId());
}

} // namespace

namespace euphony {

nlohmann::json download_models(const std::filesystem::path& executable_directory,
    const ModelDownloadProgress& progress) {
    const auto catalog = executable_directory / L"data/dependencies.json";
    std::ifstream input(catalog, std::ios::binary);
    if (!input) throw std::runtime_error("安装包缺少模型下载清单");
    const auto lock = json::parse(input).at("model");
    if (!lock.contains("download_sources") || !lock.at("download_sources").is_array() || lock.at("download_sources").empty())
        throw std::runtime_error("模型下载清单没有可用来源");
    const auto root = user_directory() / L"models";
    const auto revision = wide(lock.at("revision").get<std::string>());
    const auto final_root = root / revision;
    const auto model_directory = final_root / L"model";
    const auto dictionary_directory = final_root / L"base";
    std::error_code ignored;
    std::filesystem::create_directories(root);
    if (std::filesystem::is_directory(model_directory) && std::filesystem::is_directory(dictionary_directory)) {
        read_manifest(model_directory, "model");
        read_manifest(dictionary_directory, "dictionary");
        return {{"ok", true}, {"reused", true}, {"revision", lock.at("revision")},
            {"model_directory", utf8(model_directory.wstring())},
            {"dictionary_directory", utf8(dictionary_directory.wstring())}};
    }
    if (std::filesystem::exists(final_root)) throw std::runtime_error("模型目录已存在但不完整，请手动移走后重试");
    const auto staging = root / (revision + L".staging-" + wide(unique_suffix()));
    std::filesystem::create_directories(staging);
    try {
        if (progress) progress({{"phase", "starting"}});
        const auto model = download_with_fallback(lock, lock.at("packages").at("model"), "model", staging, progress);
        const auto base = download_with_fallback(lock, lock.at("packages").at("base"), "base", staging, progress);
        if (progress) progress({{"phase", "extracting"}});
        extract_archive(model.archive, staging / L"model");
        extract_archive(base.archive, staging / L"base");
        read_manifest(staging / L"model", "model");
        read_manifest(staging / L"base", "dictionary");
        std::filesystem::remove(model.archive, ignored);
        std::filesystem::remove(base.archive, ignored);
        std::filesystem::rename(staging, final_root);
        if (progress) progress({{"phase", "completed"}});
        return {{"ok", true}, {"reused", false}, {"revision", lock.at("revision")},
            {"model_directory", utf8(model_directory.wstring())},
            {"dictionary_directory", utf8(dictionary_directory.wstring())},
            {"model_source", model.source}, {"dictionary_source", base.source}};
    } catch (...) {
        std::filesystem::remove_all(staging, ignored);
        throw;
    }
}

} // namespace euphony
