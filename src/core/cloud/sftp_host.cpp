// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/cloud/sftp_host.h"

#include <algorithm>
#include <array>
#include <cstring>
#include <filesystem>
#include <system_error>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/select.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>
#endif

#include <libssh2.h>
#include <libssh2_sftp.h>

#include "common/logging.h"

namespace Core::Cloud {

namespace {
constexpr size_t MaxDownloadSize = 4ULL * 1024 * 1024 * 1024;
constexpr int ConnectTimeoutSeconds = 15;

#ifdef _WIN32
using SocketHandle = SOCKET;
using SockLen = int;
constexpr SocketHandle InvalidSocket = INVALID_SOCKET;
void CloseSocket(SocketHandle socket) {
    closesocket(socket);
}
#else
using SocketHandle = int;
using SockLen = socklen_t;
constexpr SocketHandle InvalidSocket = -1;
void CloseSocket(SocketHandle socket) {
    close(socket);
}
#endif


int ConnectWithTimeout(SocketHandle socket, const sockaddr* address, SockLen length) {
#ifdef _WIN32
    u_long non_blocking = 1;
    ioctlsocket(socket, FIONBIO, &non_blocking);
#else
    const int flags = fcntl(socket, F_GETFL, 0);
    fcntl(socket, F_SETFL, flags | O_NONBLOCK);
#endif

    int result = ::connect(socket, address, static_cast<int>(length));
    if (result != 0) {
        fd_set write_set;
        FD_ZERO(&write_set);
        FD_SET(socket, &write_set);
        fd_set error_set = write_set;

        timeval timeout{};
        timeout.tv_sec = ConnectTimeoutSeconds;

        result = select(static_cast<int>(socket) + 1, nullptr, &write_set, &error_set, &timeout);
        if (result <= 0) {
            return -1;
        }

        int error = 0;
        SockLen error_length = sizeof(error);
        if (getsockopt(socket, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error),
                       &error_length) != 0 ||
            error != 0) {
            return -1;
        }
        result = 0;
    }

#ifdef _WIN32
    non_blocking = 0;
    ioctlsocket(socket, FIONBIO, &non_blocking);
#else
    fcntl(socket, F_SETFL, flags);
#endif
    return result;
}


int KnownHostKeyType(int key_type) {
    switch (key_type) {
    case LIBSSH2_HOSTKEY_TYPE_RSA:
        return LIBSSH2_KNOWNHOST_KEY_SSHRSA;
    case LIBSSH2_HOSTKEY_TYPE_DSS:
        return LIBSSH2_KNOWNHOST_KEY_SSHDSS;
    case LIBSSH2_HOSTKEY_TYPE_ECDSA_256:
        return LIBSSH2_KNOWNHOST_KEY_ECDSA_256;
    case LIBSSH2_HOSTKEY_TYPE_ECDSA_384:
        return LIBSSH2_KNOWNHOST_KEY_ECDSA_384;
    case LIBSSH2_HOSTKEY_TYPE_ECDSA_521:
        return LIBSSH2_KNOWNHOST_KEY_ECDSA_521;
    case LIBSSH2_HOSTKEY_TYPE_ED25519:
        return LIBSSH2_KNOWNHOST_KEY_ED25519;
    default:
        return 0;
    }
}

void SetIoTimeouts(SocketHandle socket) {
    timeval timeout{};
    timeout.tv_sec = ConnectTimeoutSeconds;
    setsockopt(socket, SOL_SOCKET, SO_RCVTIMEO, reinterpret_cast<const char*>(&timeout),
               sizeof(timeout));
    setsockopt(socket, SOL_SOCKET, SO_SNDTIMEO, reinterpret_cast<const char*>(&timeout),
               sizeof(timeout));
}
}

struct SftpHost::Impl {
    LIBSSH2_SESSION* session{};
    LIBSSH2_SFTP* sftp{};
    SocketHandle socket{InvalidSocket};
    std::string host;
    u16 port{};
};

SftpHost::~SftpHost() {
    if (impl == nullptr) {
        return;
    }
    if (impl->sftp != nullptr) {
        libssh2_sftp_shutdown(impl->sftp);
    }
    if (impl->session != nullptr) {
        libssh2_session_disconnect(impl->session, "bye");
        libssh2_session_free(impl->session);
    }
    if (impl->socket != InvalidSocket) {
        CloseSocket(impl->socket);
    }
#ifdef _WIN32
    WSACleanup();
#endif
}

std::string SftpHost::Name() const {
    return "sftp://" + impl->host;
}

std::string SftpHost::FullPath(std::string_view path) const {
    std::string full = base;
    while (!full.empty() && full.back() == '/') {
        full.pop_back();
    }
    if (!full.empty() && !path.empty()) {
        full.push_back('/');
    }
    full.append(path);
    return full;
}

Status SftpHost::EnsureParentDirectory(std::string_view path) const {
    const size_t slash = path.rfind('/');
    if (slash == std::string_view::npos) {
        return Status::Ok();
    }

    std::string current = base;
    while (!current.empty() && current.back() == '/') {
        current.pop_back();
    }

    const std::string_view parent = path.substr(0, slash);
    size_t start = 0;
    while (start <= parent.size()) {
        const size_t next = parent.find('/', start);
        const std::string_view part = parent.substr(
            start, next == std::string_view::npos ? std::string_view::npos : next - start);
        if (!part.empty()) {
            if (!current.empty()) {
                current.push_back('/');
            }
            current.append(part);

            LIBSSH2_SFTP_ATTRIBUTES attributes{};
            if (libssh2_sftp_stat(impl->sftp, current.c_str(), &attributes) != 0) {
                if (libssh2_sftp_mkdir(impl->sftp, current.c_str(), 0755) != 0 &&
                    libssh2_sftp_last_error(impl->sftp) != LIBSSH2_FX_FILE_ALREADY_EXISTS) {
                    return LastError(
                        ("cannot create the remote folder " + current).c_str());
                }
            }
        }
        if (next == std::string_view::npos) {
            break;
        }
        start = next + 1;
    }
    return Status::Ok();
}

Status SftpHost::LastError(const char* what) const {
    char* message = nullptr;
    int length = 0;
    libssh2_session_last_error(impl->session, &message, &length, 0);
    const std::string text = message != nullptr ? std::string{message, static_cast<size_t>(length)}
                                                : std::string{"unknown SFTP error"};
    return Status::Fail(Error::Io, std::string{what} + ": " + text);
}

std::unique_ptr<SftpHost> SftpHost::Connect(const ProviderConfig& config,
                                           const std::filesystem::path& known_hosts,
                                           std::string& error) {
#ifdef _WIN32
    WSADATA data;
    WSAStartup(MAKEWORD(2, 2), &data);
#endif

    std::unique_ptr<SftpHost> host{new SftpHost{}};
    host->impl = std::make_unique<Impl>();
    host->base = config.path;
    host->impl->host = config.url;
    host->impl->port = config.EffectivePort();


    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* addresses = nullptr;
    const std::string port_text = std::to_string(host->impl->port);
    if (getaddrinfo(host->impl->host.c_str(), port_text.c_str(), &hints, &addresses) != 0) {
        error = "cannot resolve " + host->impl->host;
        return nullptr;
    }

    SocketHandle socket = InvalidSocket;
    for (addrinfo* address = addresses; address != nullptr; address = address->ai_next) {
        socket = ::socket(address->ai_family, address->ai_socktype, address->ai_protocol);
        if (socket == InvalidSocket) {
            continue;
        }
        if (ConnectWithTimeout(socket, address->ai_addr,
                               static_cast<SockLen>(address->ai_addrlen)) == 0) {
            break;
        }
        CloseSocket(socket);
        socket = InvalidSocket;
    }
    freeaddrinfo(addresses);

    if (socket == InvalidSocket) {
        error = "cannot connect to " + host->impl->host + ":" + port_text;
        return nullptr;
    }
    host->impl->socket = socket;
    SetIoTimeouts(socket);

    if (libssh2_init(0) != 0) {
        error = "libssh2 failed to initialize";
        return nullptr;
    }

    host->impl->session = libssh2_session_init();
    if (host->impl->session == nullptr) {
        error = "cannot start an SSH session";
        return nullptr;
    }
    libssh2_session_set_blocking(host->impl->session, 1);


    libssh2_session_set_timeout(host->impl->session, 30'000L);

    if (libssh2_session_handshake(host->impl->session, static_cast<libssh2_socket_t>(socket)) != 0) {
        error = "SSH handshake failed";
        return nullptr;
    }


    size_t key_length = 0;
    int key_type = 0;
    const char* key = libssh2_session_hostkey(host->impl->session, &key_length, &key_type);
    if (key == nullptr) {
        error = "server sent no host key";
        return nullptr;
    }
    const int known_key_type = KnownHostKeyType(key_type);
    if (known_key_type == 0) {
        error = "server sent an unsupported host key type";
        return nullptr;
    }
    const int known_type = LIBSSH2_KNOWNHOST_TYPE_PLAIN | LIBSSH2_KNOWNHOST_KEYENC_RAW |
                           known_key_type;

    std::error_code ec;
    if (!known_hosts.parent_path().empty()) {
        std::filesystem::create_directories(known_hosts.parent_path(), ec);
    }
    LIBSSH2_KNOWNHOSTS* known = libssh2_knownhost_init(host->impl->session);
    if (known == nullptr) {
        error = "cannot read known hosts";
        return nullptr;
    }
    libssh2_knownhost_readfile(known, known_hosts.string().c_str(),
                               LIBSSH2_KNOWNHOST_FILE_OPENSSH);

    libssh2_knownhost* stored = nullptr;
    const int check = libssh2_knownhost_checkp(
        known, host->impl->host.c_str(), host->impl->port, key, key_length, known_type, &stored);
    if (check == LIBSSH2_KNOWNHOST_CHECK_MISMATCH) {
        libssh2_knownhost_free(known);
        error = "the host key of " + host->impl->host +
                " changed since last time; refusing to connect";
        return nullptr;
    }
    if (check == LIBSSH2_KNOWNHOST_CHECK_NOTFOUND) {
        const int added = libssh2_knownhost_addc(
            known, host->impl->host.c_str(), nullptr, key, key_length, nullptr, 0, known_type,
            nullptr);
        const int written = added == 0
                                ? libssh2_knownhost_writefile(
                                      known, known_hosts.string().c_str(),
                                      LIBSSH2_KNOWNHOST_FILE_OPENSSH)
                                : added;
        if (written != 0) {
            libssh2_knownhost_free(known);
            error = "cannot remember the host key of " + host->impl->host;
            return nullptr;
        }
        LOG_INFO(Frontend, "sftp: remembered the host key of {}", host->impl->host);
    }
    libssh2_knownhost_free(known);


    const std::string user = config.username;
    int result = 0;
    if (config.auth == ProviderAuth::PublicKey) {
        result = libssh2_userauth_publickey_frommemory(
            host->impl->session, user.c_str(), user.size(), nullptr, 0,
            config.private_key.c_str(), config.private_key.size(),
            config.key_passphrase.empty() ? nullptr : config.key_passphrase.c_str());
    } else {
        result = libssh2_userauth_password(host->impl->session, user.c_str(),
                                           config.password.c_str());
    }
    if (result != 0) {
        char* message = nullptr;
        int length = 0;
        libssh2_session_last_error(host->impl->session, &message, &length, 0);
        error = "SSH login failed";
        if (message != nullptr) {
            error += ": ";
            error.append(message, static_cast<size_t>(length));
        }
        return nullptr;
    }

    host->impl->sftp = libssh2_sftp_init(host->impl->session);
    if (host->impl->sftp == nullptr) {
        error = "the server refused SFTP";
        return nullptr;
    }

    return host;
}

Status SftpHost::Stat(std::string_view path, Entry& out) const {
    if (!IsValidPath(path)) {
        return Status::Fail(Error::Protocol, "invalid path");
    }

    LIBSSH2_SFTP_ATTRIBUTES attributes{};
    const std::string full = FullPath(path);
    if (libssh2_sftp_stat(impl->sftp, full.c_str(), &attributes) != 0) {
        if (libssh2_sftp_last_error(impl->sftp) == LIBSSH2_FX_NO_SUCH_FILE) {
            return Status::Fail(Error::NotFound, std::string{path});
        }
        return LastError("stat failed");
    }

    out = {};
    out.path = std::string{path};
    out.is_dir = LIBSSH2_SFTP_S_ISDIR(attributes.permissions);
    if (!out.is_dir && (attributes.flags & LIBSSH2_SFTP_ATTR_SIZE) != 0) {
        out.size = attributes.filesize;
    }
    return Status::Ok();
}

Status SftpHost::List(std::string_view prefix, std::vector<Entry>& out) const {
    out.clear();
    if (!prefix.empty() && !IsValidPath(prefix)) {
        return Status::Fail(Error::Protocol, "invalid path");
    }



    const std::string start{prefix};
    const Status walked = Walk(start, start, out);
    if (!walked) {
        return walked;
    }
    std::ranges::sort(out, {}, &Entry::path);
    return Status::Ok();
}

Status SftpHost::Walk(const std::string& directory, const std::string& relative,
                      std::vector<Entry>& out) const {
    const std::string full = FullPath(directory);
    LIBSSH2_SFTP_HANDLE* handle = libssh2_sftp_opendir(impl->sftp, full.c_str());
    if (handle == nullptr) {
        if (libssh2_sftp_last_error(impl->sftp) == LIBSSH2_FX_NO_SUCH_FILE) {
            return Status::Fail(Error::NotFound, full);
        }
        return LastError("cannot open the remote folder");
    }

    std::array<char, 1024> name{};
    Status result = Status::Ok();
    while (true) {
        LIBSSH2_SFTP_ATTRIBUTES attributes{};
        const int length = libssh2_sftp_readdir_ex(handle, name.data(), name.size(), nullptr, 0,
                                                   &attributes);
        if (length == 0) {
            break;
        }
        if (length < 0) {
            result = LastError("cannot read the remote folder");
            break;
        }

        const std::string entry_name{name.data(), static_cast<size_t>(length)};
        if (entry_name == "." || entry_name == "..") {
            continue;
        }

        Entry entry{};
        entry.path = JoinPath(relative, entry_name);
        if (!IsValidPath(entry.path)) {
            continue;
        }
        entry.is_dir = LIBSSH2_SFTP_S_ISDIR(attributes.permissions);
        if (!entry.is_dir && (attributes.flags & LIBSSH2_SFTP_ATTR_SIZE) != 0) {
            entry.size = attributes.filesize;
        }
        out.push_back(entry);

        if (entry.is_dir) {
            result = Walk(JoinPath(directory, entry_name), entry.path, out);
            if (!result) {
                break;
            }
        }
    }

    libssh2_sftp_closedir(handle);
    return result;
}

Status SftpHost::Download(std::string_view path, std::vector<u8>& out, Entry* meta) const {
    if (!IsValidPath(path)) {
        return Status::Fail(Error::Protocol, "invalid path");
    }

    Entry entry{};
    if (const Status stat = Stat(path, entry); !stat) {
        return stat;
    }
    if (entry.is_dir) {
        return Status::Fail(Error::Protocol, "is a directory");
    }
    if (entry.size > MaxDownloadSize) {
        return Status::Fail(Error::Io, "file too large");
    }

    const std::string full = FullPath(path);
    LIBSSH2_SFTP_HANDLE* handle =
        libssh2_sftp_open(impl->sftp, full.c_str(), LIBSSH2_FXF_READ, 0);
    if (handle == nullptr) {
        if (libssh2_sftp_last_error(impl->sftp) == LIBSSH2_FX_NO_SUCH_FILE) {
            return Status::Fail(Error::NotFound, std::string{path});
        }
        return LastError("cannot open the remote file");
    }

    out.clear();
    out.reserve(static_cast<size_t>(entry.size));
    std::array<u8, 64 * 1024> buffer{};
    Status result = Status::Ok();
    while (true) {
        const ssize_t read = libssh2_sftp_read(handle, reinterpret_cast<char*>(buffer.data()),
                                               buffer.size());
        if (read < 0) {
            result = LastError("cannot read the remote file");
            break;
        }
        if (read == 0) {
            break;
        }
        out.insert(out.end(), buffer.begin(), buffer.begin() + read);
        if (out.size() > MaxDownloadSize) {
            result = Status::Fail(Error::Io, "file too large");
            break;
        }
    }
    libssh2_sftp_close(handle);

    if (!result) {
        out.clear();
        return result;
    }
    if (meta != nullptr) {
        *meta = std::move(entry);
    }
    return Status::Ok();
}

Status SftpHost::Upload(std::string_view path, std::span<const u8> data,
                        const Precondition& precondition, Entry* out) {
    if (!IsValidPath(path)) {
        return Status::Fail(Error::Protocol, "invalid path");
    }
    if (precondition.kind != Precondition::Kind::Any) {
        return Status::Fail(Error::Unsupported, "SFTP cannot replace or create conditionally");
    }

    if (const Status created = EnsureParentDirectory(path); !created) {
        return created;
    }

    const std::string full = FullPath(path);
    LIBSSH2_SFTP_HANDLE* handle = libssh2_sftp_open(
        impl->sftp, full.c_str(), LIBSSH2_FXF_WRITE | LIBSSH2_FXF_CREAT | LIBSSH2_FXF_TRUNC,
        LIBSSH2_SFTP_S_IRUSR | LIBSSH2_SFTP_S_IWUSR | LIBSSH2_SFTP_S_IRGRP |
            LIBSSH2_SFTP_S_IROTH);
    if (handle == nullptr) {
        return LastError("cannot open the remote file for writing");
    }

    size_t written = 0;
    while (written < data.size()) {
        const ssize_t sent = libssh2_sftp_write(
            handle, reinterpret_cast<const char*>(data.data() + written), data.size() - written);
        if (sent < 0) {
            libssh2_sftp_close(handle);
            return LastError("cannot write the remote file");
        }
        written += static_cast<size_t>(sent);
    }
    libssh2_sftp_close(handle);

    if (out != nullptr) {
        out->path = std::string{path};
        out->size = data.size();
    }
    return Status::Ok();
}

Status SftpHost::Delete(std::string_view path) {
    if (!IsValidPath(path)) {
        return Status::Fail(Error::Protocol, "invalid path");
    }

    const std::string full = FullPath(path);
    if (libssh2_sftp_unlink(impl->sftp, full.c_str()) != 0) {
        if (libssh2_sftp_last_error(impl->sftp) == LIBSSH2_FX_NO_SUCH_FILE) {
            return Status::Fail(Error::NotFound, std::string{path});
        }
        return LastError("cannot delete the remote file");
    }
    return Status::Ok();
}

}
