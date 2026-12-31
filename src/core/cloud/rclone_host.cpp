// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/cloud/rclone_host.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <optional>
#include <string_view>
#include <system_error>
#include <vector>

#include <nlohmann/json.hpp>

#ifdef _WIN32
#include <windows.h>
#else
#include <sys/wait.h>
#include <unistd.h>
#endif

namespace Core::Cloud {

namespace fs = std::filesystem;
using Json = nlohmann::json;

namespace {

constexpr size_t MaxOutputSize = 32 * 1024 * 1024;
constexpr size_t MaxMessageSize = 512;
constexpr u64 MaxDataSize = 4ULL * 1024 * 1024 * 1024;

std::atomic<u64> temp_counter{0};

struct ProcessResult {
    int exit_code{-1};
    std::string output;
};

#ifdef _WIN32
std::wstring Widen(std::string_view text) {
    if (text.empty()) {
        return {};
    }
    const int length =
        MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
    if (length <= 0) {
        return {};
    }
    std::wstring out(static_cast<size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), length);
    return out;
}


void AppendQuoted(std::wstring& command_line, const std::wstring& argument) {
    command_line.push_back(L'"');
    size_t backslashes = 0;
    for (const wchar_t c : argument) {
        if (c == L'\\') {
            ++backslashes;
            continue;
        }
        if (c == L'"') {
            command_line.append(backslashes * 2 + 1, L'\\');
            command_line.push_back(L'"');
            backslashes = 0;
            continue;
        }
        command_line.append(backslashes, L'\\');
        backslashes = 0;
        command_line.push_back(c);
    }
    command_line.append(backslashes * 2, L'\\');
    command_line.push_back(L'"');
}
#endif

std::optional<ProcessResult> RunProcess(const std::vector<std::string>& arguments) {
    if (arguments.empty()) {
        return std::nullopt;
    }

#ifdef _WIN32
    SECURITY_ATTRIBUTES attributes{};
    attributes.nLength = sizeof(attributes);
    attributes.bInheritHandle = TRUE;

    HANDLE read_end = nullptr;
    HANDLE write_end = nullptr;
    if (!CreatePipe(&read_end, &write_end, &attributes, 0)) {
        return std::nullopt;
    }
    SetHandleInformation(read_end, HANDLE_FLAG_INHERIT, 0);

    std::wstring command_line;
    for (const std::string& argument : arguments) {
        if (!command_line.empty()) {
            command_line.push_back(L' ');
        }
        AppendQuoted(command_line, Widen(argument));
    }

    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    startup.dwFlags = STARTF_USESTDHANDLES;
    startup.hStdInput = GetStdHandle(STD_INPUT_HANDLE);
    startup.hStdOutput = write_end;
    startup.hStdError = write_end;

    PROCESS_INFORMATION process{};
    const BOOL started =
        CreateProcessW(nullptr, command_line.data(), nullptr, nullptr, TRUE, CREATE_NO_WINDOW,
                       nullptr, nullptr, &startup, &process);
    CloseHandle(write_end);
    if (!started) {
        CloseHandle(read_end);
        return std::nullopt;
    }

    ProcessResult result{};
    std::array<char, 4096> buffer{};
    DWORD read = 0;
    while (ReadFile(read_end, buffer.data(), static_cast<DWORD>(buffer.size()), &read, nullptr) &&
           read > 0) {
        result.output.append(buffer.data(), read);
        if (result.output.size() >= MaxOutputSize) {
            break;
        }
    }
    CloseHandle(read_end);

    WaitForSingleObject(process.hProcess, INFINITE);
    DWORD exit_code = 0;
    GetExitCodeProcess(process.hProcess, &exit_code);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    result.exit_code = static_cast<int>(exit_code);
    return result;
#else
    int pipe_fds[2];
    if (pipe(pipe_fds) != 0) {
        return std::nullopt;
    }

    const pid_t pid = fork();
    if (pid < 0) {
        close(pipe_fds[0]);
        close(pipe_fds[1]);
        return std::nullopt;
    }

    if (pid == 0) {
        dup2(pipe_fds[1], STDOUT_FILENO);
        dup2(pipe_fds[1], STDERR_FILENO);
        close(pipe_fds[0]);
        close(pipe_fds[1]);

        std::vector<char*> argv;
        argv.reserve(arguments.size() + 1);
        for (const std::string& argument : arguments) {
            argv.push_back(const_cast<char*>(argument.c_str()));
        }
        argv.push_back(nullptr);
        execvp(argv[0], argv.data());
        _exit(127);
    }

    close(pipe_fds[1]);
    ProcessResult result{};
    std::array<char, 4096> buffer{};
    ssize_t read = 0;
    while ((read = ::read(pipe_fds[0], buffer.data(), buffer.size())) > 0) {
        result.output.append(buffer.data(), static_cast<size_t>(read));
        if (result.output.size() >= MaxOutputSize) {
            break;
        }
    }
    close(pipe_fds[0]);

    int status = 0;
    waitpid(pid, &status, 0);
    result.exit_code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    return result;
#endif
}

std::string Trim(std::string_view text) {
    std::string out{text};
    std::ranges::replace(out, '\n', ' ');
    const auto first = out.find_first_not_of(' ');
    if (first == std::string::npos) {
        return {};
    }
    out = out.substr(first, out.find_last_not_of(' ') - first + 1);
    if (out.size() > MaxMessageSize) {
        out.resize(MaxMessageSize);
    }
    return out;
}

Status DescribeFailure(int exit_code, std::string_view output) {
    std::string lower{output};
    std::ranges::transform(lower, lower.begin(),
                           [](char c) { return static_cast<char>(std::tolower(c)); });
    const auto contains = [&lower](std::string_view needle) {
        return lower.find(needle) != std::string::npos;
    };


    if (exit_code == 3 || contains("not found") || contains("doesn't exist") ||
        contains("no such file") || contains("no such object")) {
        return Status::Fail(Error::NotFound, Trim(output));
    }
    if (contains("unauthorized") || contains("401") || contains("403") ||
        contains("token") || contains("credential")) {
        return Status::Fail(Error::Auth, Trim(output));
    }
    if (contains("connection") || contains("timeout") || contains("timed out") ||
        contains("dial tcp") || contains("no such host") || contains("network")) {
        return Status::Fail(Error::Network, Trim(output));
    }
    return Status::Fail(Error::Io,
                        Trim(output).empty() ? "rclone exited " + std::to_string(exit_code)
                                             : Trim(output));
}

fs::path MakeTempFile(std::string_view extension) {
    std::error_code ec;
    const fs::path directory = fs::temp_directory_path(ec);
    const std::string name = "eglantine-cloud-" +
                             std::to_string(static_cast<unsigned long long>(temp_counter.fetch_add(
                                 1))) +
                             std::string{extension};
    if (ec) {
        return fs::path{name};
    }
    return directory / name;
}

struct TempFile {
    fs::path path;

    TempFile() : path{MakeTempFile(".tmp")} {}
    ~TempFile() {
        std::error_code ignored;
        fs::remove(path, ignored);
    }
    TempFile(const TempFile&) = delete;
    TempFile& operator=(const TempFile&) = delete;
};
}

RcloneHost::RcloneHost(RcloneConfig config_) : config{std::move(config_)} {
    while (config.remote.size() > 1 && config.remote.back() == '/') {
        config.remote.pop_back();
    }
}

std::string RcloneHost::Name() const {
    return "rclone:" + config.remote;
}

std::string RcloneHost::RemotePath(std::string_view path) const {
    if (path.empty()) {
        return config.remote;
    }
    return config.remote + '/' + std::string{path};
}

Status RcloneHost::RunCommand(const std::vector<std::string>& arguments, std::string& output) const {
    std::vector<std::string> command;
    command.reserve(arguments.size() + 12);
    command.push_back(config.executable.string());
    if (!config.config_file.empty()) {
        command.emplace_back("--config");
        command.push_back(config.config_file.string());
    }
    command.emplace_back("--log-level");
    command.emplace_back("ERROR");
    command.emplace_back("--stats");
    command.emplace_back("0");
    command.emplace_back("--retries");
    command.emplace_back("1");
    command.emplace_back("--low-level-retries");
    command.emplace_back("1");
    command.emplace_back("--contimeout");
    command.emplace_back("15s");
    command.emplace_back("--timeout");
    command.emplace_back("2m");
    command.insert(command.end(), arguments.begin(), arguments.end());

    const std::optional<ProcessResult> result = RunProcess(command);
    if (!result) {
        return Status::Fail(Error::Io, "could not start " + config.executable.string());
    }
    output = result->output;
    if (result->exit_code == 0) {
        return Status::Ok();
    }
    return DescribeFailure(result->exit_code, result->output);
}

Status RcloneHost::Stat(std::string_view path, Entry& out) const {
    if (!path.empty() && !IsValidPath(path)) {
        return Status::Fail(Error::Protocol, "invalid path");
    }

    std::string output;
    const Status status = RunCommand({"lsjson", "--stat", "--no-mimetype", RemotePath(path)}, output);
    if (!status) {
        return status;
    }

    const Json parsed = Json::parse(output, nullptr, false);
    if (parsed.is_discarded()) {
        return Status::Fail(Error::Protocol, "unreadable listing");
    }
    if (!parsed.is_object() || parsed.empty()) {
        return Status::Fail(Error::NotFound, std::string{path});
    }

    out = {};
    out.path = std::string{path};
    out.is_dir = parsed.value("IsDir", false);
    if (!out.is_dir) {
        out.size = parsed.value("Size", u64{0});
    }
    return Status::Ok();
}

Status RcloneHost::List(std::string_view prefix, std::vector<Entry>& out) const {
    out.clear();
    if (!prefix.empty() && !IsValidPath(prefix)) {
        return Status::Fail(Error::Protocol, "invalid path");
    }

    std::string output;
    const Status status = RunCommand({"lsjson", "-R", "--no-mimetype", RemotePath(prefix)}, output);
    if (!status) {
        return status;
    }

    const Json parsed = Json::parse(output, nullptr, false);
    if (parsed.is_discarded() || !parsed.is_array()) {
        return Status::Fail(Error::Protocol, "unreadable listing");
    }

    out.reserve(parsed.size());
    for (const Json& item : parsed) {
        const std::string relative = item.value("Path", std::string{});
        if (relative.empty()) {
            continue;
        }

        Entry entry{};
        entry.path = JoinPath(prefix, relative);
        if (!IsValidPath(entry.path)) {
            return Status::Fail(Error::Protocol, "host returned an unusable path");
        }
        entry.is_dir = item.value("IsDir", false);
        if (!entry.is_dir) {
            entry.size = item.value("Size", u64{0});
        }
        out.push_back(std::move(entry));
    }

    std::ranges::sort(out, {}, &Entry::path);
    return Status::Ok();
}

Status RcloneHost::Download(std::string_view path, std::vector<u8>& out, Entry* meta) const {
    if (!IsValidPath(path)) {
        return Status::Fail(Error::Protocol, "invalid path");
    }

    if (meta != nullptr) {
        const Status status = Stat(path, *meta);
        if (!status) {
            return status;
        }
        if (meta->size > MaxDataSize) {
            return Status::Fail(Error::Io, "file too large");
        }
    }

    const TempFile temp;
    std::string output;
    if (const Status status = RunCommand({"copyto", RemotePath(path), temp.path.string()}, output);
        !status) {
        return status;
    }

    std::error_code ec;
    const u64 size = fs::file_size(temp.path, ec);
    if (ec) {
        return Status::Fail(Error::Io, "download did not produce a file");
    }
    if (size > MaxDataSize) {
        return Status::Fail(Error::Io, "file too large");
    }

    out.resize(static_cast<size_t>(size));
    FILE* file = std::fopen(temp.path.string().c_str(), "rb");
    if (file == nullptr) {
        out.clear();
        return Status::Fail(Error::Io, "cannot read download");
    }
    const size_t read = out.empty() ? 0 : std::fread(out.data(), 1, out.size(), file);
    std::fclose(file);
    if (read != out.size()) {
        out.clear();
        return Status::Fail(Error::Io, "short read");
    }
    return Status::Ok();
}

Status RcloneHost::Upload(std::string_view path, std::span<const u8> data,
                          const Precondition& precondition, Entry* out) {
    if (!IsValidPath(path)) {
        return Status::Fail(Error::Protocol, "invalid path");
    }
    if (precondition.kind != Precondition::Kind::Any) {
        return Status::Fail(Error::Unsupported,
                            "rclone cannot create or replace only conditionally");
    }

    const TempFile temp;
    FILE* file = std::fopen(temp.path.string().c_str(), "wb");
    if (file == nullptr) {
        return Status::Fail(Error::Io, "cannot stage upload");
    }
    const size_t written = data.empty() ? 0 : std::fwrite(data.data(), 1, data.size(), file);
    std::fclose(file);
    if (written != data.size()) {
        return Status::Fail(Error::Io, "short write");
    }

    std::string output;
    if (const Status status = RunCommand({"copyto", temp.path.string(), RemotePath(path)}, output);
        !status) {
        return status;
    }

    if (out != nullptr) {
        out->path = std::string{path};
        out->is_dir = false;
        out->size = data.size();
    }
    return Status::Ok();
}

Status RcloneHost::Delete(std::string_view path) {
    if (!IsValidPath(path)) {
        return Status::Fail(Error::Protocol, "invalid path");
    }

    std::string output;
    return RunCommand({"deletefile", RemotePath(path)}, output);
}

}
