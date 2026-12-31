// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/cloud/webdav_host.h"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <exception>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "common/httplib.h"
#include "common/net/ca_store.h"

namespace Core::Cloud {

namespace {
constexpr u64 MaxDataSize = 4ULL * 1024 * 1024 * 1024;

struct UrlParts {
    std::string origin;
    std::string host;
    int port{};
    std::string base_path;
};

std::string_view Trim(std::string_view text) {
    const auto first = text.find_first_not_of(" \t\r\n");
    if (first == std::string_view::npos) {
        return {};
    }
    const auto last = text.find_last_not_of(" \t\r\n");
    return text.substr(first, last - first + 1);
}

bool IsUnreserved(char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
           c == '-' || c == '.' || c == '_' || c == '~';
}

std::string PercentDecode(std::string_view text) {
    auto hex = [](char c) -> int {
        if (c >= '0' && c <= '9') {
            return c - '0';
        }
        if (c >= 'a' && c <= 'f') {
            return c - 'a' + 10;
        }
        if (c >= 'A' && c <= 'F') {
            return c - 'A' + 10;
        }
        return -1;
    };
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size(); ++i) {
        if (text[i] == '%' && i + 2 < text.size()) {
            const int high = hex(text[i + 1]);
            const int low = hex(text[i + 2]);
            if (high >= 0 && low >= 0) {
                out.push_back(static_cast<char>((high << 4) | low));
                i += 2;
                continue;
            }
        }
        out.push_back(text[i]);
    }
    return out;
}

std::string PathEncode(std::string_view path) {
    static constexpr char Hex[] = "0123456789ABCDEF";
    std::string out;
    out.reserve(path.size());
    for (const char raw : path) {
        const auto c = static_cast<unsigned char>(raw);
        if (raw == '/' || IsUnreserved(raw)) {
            out.push_back(raw);
        } else {
            out.push_back('%');
            out.push_back(Hex[c >> 4]);
            out.push_back(Hex[c & 0x0F]);
        }
    }
    return out;
}

std::string XmlUnescape(std::string_view text) {
    std::string out;
    out.reserve(text.size());
    for (size_t i = 0; i < text.size();) {
        if (text[i] == '&') {
            const size_t end = text.find(';', i + 1);
            if (end != std::string_view::npos) {
                const std::string_view entity = text.substr(i + 1, end - i - 1);
                const auto append = [&](std::string_view value) {
                    out.append(value);
                    i = end + 1;
                };
                if (entity == "amp") {
                    append("&");
                    continue;
                }
                if (entity == "lt") {
                    append("<");
                    continue;
                }
                if (entity == "gt") {
                    append(">");
                    continue;
                }
                if (entity == "quot") {
                    append("\"");
                    continue;
                }
                if (entity == "apos") {
                    append("'");
                    continue;
                }
            }
        }
        out.push_back(text[i++]);
    }
    return out;
}

std::string_view LocalName(std::string_view name) {
    const size_t colon = name.rfind(':');
    return colon == std::string_view::npos ? name : name.substr(colon + 1);
}

struct Tag {
    std::string_view name;
    size_t start{};
    size_t end{};
    bool closing{};
    bool self_closing{};
};

std::optional<Tag> NextTag(std::string_view xml, size_t& pos) {
    while (pos < xml.size()) {
        const size_t start = xml.find('<', pos);
        if (start == std::string_view::npos) {
            pos = xml.size();
            return std::nullopt;
        }
        if (xml.substr(start, 4) == "<!--") {
            const size_t end = xml.find("-->", start + 4);
            pos = end == std::string_view::npos ? xml.size() : end + 3;
            continue;
        }
        if (xml.substr(start, 9) == "<![CDATA[") {
            const size_t end = xml.find("]]>", start + 9);
            pos = end == std::string_view::npos ? xml.size() : end + 3;
            continue;
        }
        if (xml.substr(start, 2) == "<?") {
            const size_t end = xml.find("?>", start + 2);
            pos = end == std::string_view::npos ? xml.size() : end + 2;
            continue;
        }
        bool in_quote = false;
        char quote = '\0';
        size_t gt = start + 1;
        for (; gt < xml.size(); ++gt) {
            const char c = xml[gt];
            if (in_quote) {
                if (c == quote) {
                    in_quote = false;
                }
                continue;
            }
            if (c == '"' || c == '\'') {
                in_quote = true;
                quote = c;
                continue;
            }
            if (c == '>') {
                break;
            }
        }
        if (gt >= xml.size()) {
            pos = xml.size();
            return std::nullopt;
        }
        std::string_view content = xml.substr(start + 1, gt - start - 1);
        pos = gt + 1;
        if (content.empty() || content.front() == '!') {
            continue;
        }
        bool closing = false;
        if (content.front() == '/') {
            closing = true;
            content.remove_prefix(1);
        }
        content = Trim(content);
        bool self_closing = false;
        if (!closing && !content.empty() && content.back() == '/') {
            self_closing = true;
            content.remove_suffix(1);
            content = Trim(content);
        }
        if (content.empty()) {
            continue;
        }
        size_t name_end = 0;
        while (name_end < content.size() && content[name_end] != ' ' &&
               content[name_end] != '\t' && content[name_end] != '\r' &&
               content[name_end] != '\n') {
            ++name_end;
        }
        return Tag{content.substr(0, name_end), start, gt, closing, self_closing};
    }
    return std::nullopt;
}

std::vector<std::string_view> Elements(std::string_view xml, std::string_view local) {
    std::vector<std::string_view> out;
    size_t pos = 0;
    while (const auto tag = NextTag(xml, pos)) {
        if (tag->closing || tag->self_closing || LocalName(tag->name) != local) {
            continue;
        }
        const size_t inner_start = tag->end + 1;
        size_t scan = inner_start;
        int depth = 1;
        std::optional<Tag> close;
        while (const auto candidate = NextTag(xml, scan)) {
            if (LocalName(candidate->name) != local) {
                continue;
            }
            if (candidate->closing) {
                --depth;
                if (depth == 0) {
                    close = candidate;
                    break;
                }
            } else if (!candidate->self_closing) {
                ++depth;
            }
        }
        if (!close) {
            break;
        }
        out.push_back(xml.substr(inner_start, close->start - inner_start));
        pos = close->end + 1;
    }
    return out;
}

std::optional<std::string_view> ElementContent(std::string_view xml, std::string_view local) {
    size_t pos = 0;
    while (const auto tag = NextTag(xml, pos)) {
        if (tag->closing || LocalName(tag->name) != local) {
            continue;
        }
        if (tag->self_closing) {
            return std::string_view{};
        }
        const size_t inner_start = tag->end + 1;
        size_t scan = inner_start;
        int depth = 1;
        while (const auto candidate = NextTag(xml, scan)) {
            if (LocalName(candidate->name) != local) {
                continue;
            }
            if (candidate->closing) {
                --depth;
                if (depth == 0) {
                    return xml.substr(inner_start, candidate->start - inner_start);
                }
            } else if (!candidate->self_closing) {
                ++depth;
            }
        }
        return std::nullopt;
    }
    return std::nullopt;
}

bool HasElement(std::string_view xml, std::string_view local) {
    size_t pos = 0;
    while (const auto tag = NextTag(xml, pos)) {
        if (!tag->closing && LocalName(tag->name) == local) {
            return true;
        }
    }
    return false;
}

bool ParsePort(std::string_view text, int& port) {
    if (text.empty()) {
        return false;
    }
    unsigned int value = 0;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value);
    if (result.ec != std::errc{} || result.ptr != text.data() + text.size() || value == 0 ||
        value > 65535) {
        return false;
    }
    port = static_cast<int>(value);
    return true;
}

std::optional<UrlParts> ParseUrl(const std::string& url, std::string& error) {
    const std::string_view text{Trim(url)};
    const size_t scheme_end = text.find("://");
    if (scheme_end == std::string_view::npos) {
        error = "the URL must start with http:// or https://";
        return std::nullopt;
    }
    std::string scheme{text.substr(0, scheme_end)};
    std::ranges::transform(scheme, scheme.begin(), [](char c) {
        return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
    });
    if (scheme != "http" && scheme != "https") {
        error = "the URL must start with http:// or https://";
        return std::nullopt;
    }
    const std::string_view rest = text.substr(scheme_end + 3);
    const size_t slash = rest.find('/');
    std::string_view authority = slash == std::string_view::npos ? rest : rest.substr(0, slash);
    std::string_view raw_path = slash == std::string_view::npos ? std::string_view{"/"}
                                                                : rest.substr(slash);
    if (const size_t at = authority.rfind('@'); at != std::string_view::npos) {
        authority = authority.substr(at + 1);
    }
    if (authority.empty()) {
        error = "the URL has no host";
        return std::nullopt;
    }

    std::string host;
    std::optional<int> port;
    if (authority.front() == '[') {
        const size_t close = authority.find(']');
        if (close == std::string_view::npos) {
            error = "the URL has an invalid IPv6 address";
            return std::nullopt;
        }
        host = std::string{authority.substr(1, close - 1)};
        if (close + 1 < authority.size()) {
            if (authority[close + 1] != ':') {
                error = "the URL has an invalid port";
                return std::nullopt;
            }
            int value = 0;
            if (!ParsePort(authority.substr(close + 2), value)) {
                error = "the URL has an invalid port";
                return std::nullopt;
            }
            port = value;
        }
    } else if (const size_t colon = authority.rfind(':');
               colon != std::string_view::npos &&
               authority.find(':') == colon) {
        host = std::string{authority.substr(0, colon)};
        int value = 0;
        if (!ParsePort(authority.substr(colon + 1), value)) {
            error = "the URL has an invalid port";
            return std::nullopt;
        }
        port = value;
    } else {
        host = std::string{authority};
    }
    if (host.empty()) {
        error = "the URL has no host";
        return std::nullopt;
    }

    const bool secure = scheme == "https";
    const int default_port = secure ? 443 : 80;
    const int effective_port = port.value_or(default_port);
    const std::string host_part = authority.front() == '[' ? "[" + host + "]" : host;
    std::string origin = scheme + "://" + host_part;
    if (effective_port != default_port) {
        origin += ":" + std::to_string(effective_port);
    }

    std::string path_text{raw_path};
    if (const size_t query = path_text.find('?'); query != std::string::npos) {
        path_text.erase(query);
    }
    std::string decoded = PercentDecode(path_text);
    if (decoded.empty()) {
        decoded = "/";
    }
    if (decoded.front() != '/') {
        decoded.insert(decoded.begin(), '/');
    }
    while (decoded.size() > 1 && decoded.back() == '/') {
        decoded.pop_back();
    }
    if (decoded == "/") {
        decoded.clear();
    }
    const std::string_view decoded_view{decoded};
    size_t start = 0;
    while (start < decoded_view.size()) {
        const size_t next = decoded_view.find('/', start);
        const std::string_view segment = decoded_view.substr(
            start, next == std::string_view::npos ? std::string_view::npos : next - start);
        if (segment == "." || segment == "..") {
            error = "the URL folder path is invalid";
            return std::nullopt;
        }
        if (next == std::string::npos) {
            break;
        }
        start = next + 1;
    }

    UrlParts parts{};
    parts.origin = std::move(origin);
    parts.host = std::move(host);
    parts.port = effective_port;
    parts.base_path = std::move(decoded);
    return parts;
}

struct DavEntry {
    std::string path;
    bool is_dir{};
    u64 size{};
    std::string revision;
};

bool IsSuccessfulStatus(std::string_view status_line) {
    const size_t first_space = status_line.find(' ');
    if (first_space == std::string_view::npos) {
        return false;
    }
    const std::string_view rest = Trim(status_line.substr(first_space + 1));
    return rest.starts_with("200");
}

std::optional<std::string> HrefToPath(std::string_view href, std::string_view base_path) {
    std::string text = XmlUnescape(Trim(href));
    if (const size_t scheme = text.find("://"); scheme != std::string::npos) {
        const size_t slash = text.find('/', scheme + 3);
        text = slash == std::string::npos ? "/" : text.substr(slash);
    }
    if (text.empty()) {
        return std::nullopt;
    }
    if (text.front() != '/') {
        text.insert(text.begin(), '/');
    }
    std::string decoded = PercentDecode(text);
    while (decoded.size() > 1 && decoded.back() == '/') {
        decoded.pop_back();
    }
    if (base_path.empty()) {
        if (decoded == "/") {
            return std::string{};
        }
        return decoded.substr(1);
    }
    if (decoded == base_path) {
        return std::string{};
    }
    if (decoded.size() <= base_path.size() || !decoded.starts_with(base_path) ||
        decoded[base_path.size()] != '/') {
        return std::nullopt;
    }
    return decoded.substr(base_path.size() + 1);
}

std::vector<DavEntry> ParseMultistatus(std::string_view xml, std::string_view base_path) {
    std::vector<DavEntry> entries;
    for (const std::string_view response : Elements(xml, "response")) {
        const auto href = ElementContent(response, "href");
        if (!href) {
            continue;
        }
        const auto path = HrefToPath(*href, base_path);
        if (!path || path->empty()) {
            continue;
        }

        bool is_dir = false;
        u64 size = 0;
        std::string revision;
        bool parsed_prop = false;
        const auto propstats = Elements(response, "propstat");
        for (const std::string_view propstat : propstats) {
            if (const auto status = ElementContent(propstat, "status"); status &&
                !IsSuccessfulStatus(*status)) {
                continue;
            }
            const auto prop = ElementContent(propstat, "prop");
            if (!prop) {
                continue;
            }
            parsed_prop = true;
            if (const auto type = ElementContent(*prop, "resourcetype")) {
                is_dir = HasElement(*type, "collection");
            }
            if (const auto length = ElementContent(*prop, "getcontentlength")) {
                const std::string_view value = Trim(*length);
                u64 parsed = 0;
                const auto result =
                    std::from_chars(value.data(), value.data() + value.size(), parsed);
                if (result.ec == std::errc{} && result.ptr == value.data() + value.size()) {
                    size = parsed;
                }
            }
            if (const auto etag = ElementContent(*prop, "getetag")) {
                std::string value{Trim(*etag)};
                if (value.size() >= 2 && value.front() == '"' && value.back() == '"') {
                    value = value.substr(1, value.size() - 2);
                }
                revision = std::move(value);
            }
        }
        if (!parsed_prop && !propstats.empty()) {
            continue;
        }
        DavEntry entry{};
        entry.path = *path;
        entry.is_dir = is_dir;
        entry.size = size;
        entry.revision = std::move(revision);
        entries.push_back(std::move(entry));
    }
    return entries;
}

std::string ResponseDetail(const httplib::Response& response) {
    std::string detail{Trim(response.body)};
    if (detail.size() > 200) {
        detail.resize(200);
    }
    return detail.empty() ? response.reason : detail;
}
}

struct WebdavHost::Impl {
    UrlParts url;
    std::unique_ptr<httplib::Client> client;
    mutable std::set<std::string> known_directories;

    [[nodiscard]] std::string RequestPath(std::string_view relative) const {
        const std::string base = PathEncode(url.base_path);
        if (relative.empty()) {
            return base.empty() ? "/" : base;
        }
        const std::string encoded = PathEncode(relative);
        return base.empty() ? "/" + encoded : base + "/" + encoded;
    }
};

WebdavHost::WebdavHost(std::unique_ptr<Impl> impl_) : impl{std::move(impl_)} {}

WebdavHost::~WebdavHost() = default;

std::unique_ptr<WebdavHost> WebdavHost::Create(const ProviderConfig& config, std::string& error) {
    std::string parse_error;
    auto parts = ParseUrl(config.url, parse_error);
    if (!parts) {
        error = parse_error;
        return nullptr;
    }
    auto impl = std::make_unique<Impl>();
    impl->url = std::move(*parts);
    try {
        impl->client = std::make_unique<httplib::Client>(impl->url.origin);
    } catch (const std::exception& e) {
        error = e.what();
        return nullptr;
    }
    if (!impl->client->is_valid()) {
        error = "invalid WebDAV URL";
        return nullptr;
    }
    impl->client->set_path_encode(false);
    impl->client->set_connection_timeout(15);
    impl->client->set_read_timeout(60);
    impl->client->set_write_timeout(60);
    impl->client->set_follow_location(false);
    impl->client->set_default_headers({{"User-Agent", "Eglantine"}});
    if (!config.username.empty() || !config.password.empty()) {
        impl->client->set_basic_auth(config.username, config.password);
    }
    if (!config.allow_insecure) {
        Common::Net::ConfigureCaStore(*impl->client);
    } else {
        impl->client->enable_server_certificate_verification(false);
    }
    return std::unique_ptr<WebdavHost>(new WebdavHost(std::move(impl)));
}

std::string WebdavHost::Name() const {
    return "webdav://" + impl->url.host;
}

namespace {
Status ClassifyResponse(const httplib::Result& result, std::string_view what) {
    if (!result) {
        return Status::Fail(Error::Network,
                            std::string{what} + ": " + httplib::to_string(result.error()));
    }
    const int status = result->status;
    if (status >= 200 && status < 300) {
        return Status::Ok();
    }
    if (status == 401 || status == 403) {
        return Status::Fail(Error::Auth, std::string{what} + ": authentication failed");
    }
    if (status == 404 || status == 410) {
        return Status::Fail(Error::NotFound, std::string{what} + ": not found");
    }
    return Status::Fail(Error::Io, std::string{what} + ": HTTP " + std::to_string(status) + " " +
                                      ResponseDetail(*result));
}

Status SendRequest(httplib::Client& client, const httplib::Request& request,
                   httplib::Result& result, std::string_view what) {
    try {
        result = client.send(request);
    } catch (const std::exception& e) {
        return Status::Fail(Error::Network, std::string{what} + ": " + e.what());
    }
    return ClassifyResponse(result, what);
}
}

Status WebdavHost::Stat(std::string_view path, Entry& out) const {
    if (!IsValidPath(path)) {
        return Status::Fail(Error::Protocol, "invalid path");
    }
    httplib::Request request;
    request.method = "PROPFIND";
    request.path = impl->RequestPath(path);
    request.headers = {{"Depth", "0"}, {"Content-Type", "application/xml; charset=utf-8"}};
    request.body =
        "<?xml version=\"1.0\"?>"
        "<d:propfind xmlns:d=\"DAV:\"><d:allprop/></d:propfind>";
    httplib::Result result;
    const Status sent = SendRequest(*impl->client, request, result, "stat");
    if (!sent) {
        return sent;
    }
    if (result->status != 207) {
        return Status::Fail(Error::Protocol,
                            "stat failed: unexpected HTTP " + std::to_string(result->status));
    }
    const std::vector<DavEntry> entries = ParseMultistatus(result->body, impl->url.base_path);
    for (const DavEntry& entry : entries) {
        if (entry.path != path) {
            continue;
        }
        out = {};
        out.path = entry.path;
        out.is_dir = entry.is_dir;
        out.size = entry.size;
        if (!entry.revision.empty()) {
            out.revision = entry.revision;
        }
        return Status::Ok();
    }
    return Status::Fail(Error::Protocol, "stat failed: unreadable listing");
}

Status WebdavHost::List(std::string_view prefix, std::vector<Entry>& out) const {
    out.clear();
    if (!prefix.empty() && !IsValidPath(prefix)) {
        return Status::Fail(Error::Protocol, "invalid path");
    }

    std::vector<std::string> pending{std::string{prefix}};
    while (!pending.empty()) {
        std::string directory = std::move(pending.back());
        pending.pop_back();
        httplib::Request request;
        request.method = "PROPFIND";
        request.path = impl->RequestPath(directory);
        request.headers = {{"Depth", "1"}, {"Content-Type", "application/xml; charset=utf-8"}};
        request.body =
            "<?xml version=\"1.0\"?>"
            "<d:propfind xmlns:d=\"DAV:\"><d:allprop/></d:propfind>";
        httplib::Result result;
        const Status sent = SendRequest(*impl->client, request, result, "list");
        if (!sent) {
            return sent;
        }
        if (result->status != 207) {
            return Status::Fail(Error::Protocol,
                                "list failed: unexpected HTTP " +
                                    std::to_string(result->status));
        }
        const std::vector<DavEntry> entries =
            ParseMultistatus(result->body, impl->url.base_path);
        for (const DavEntry& item : entries) {
            if (item.path == directory) {
                continue;
            }
            if (!directory.empty()) {
                if (item.path.size() <= directory.size() + 1 ||
                    !item.path.starts_with(directory) ||
                    item.path[directory.size()] != '/') {
                    continue;
                }
            }
            if (!IsValidPath(item.path)) {
                continue;
            }
            Entry entry{};
            entry.path = item.path;
            entry.is_dir = item.is_dir;
            entry.size = item.size;
            if (!item.revision.empty()) {
                entry.revision = item.revision;
            }
            out.push_back(entry);
            if (item.is_dir) {
                pending.push_back(item.path);
            }
        }
    }
    std::ranges::sort(out, {}, &Entry::path);
    return Status::Ok();
}

Status WebdavHost::Download(std::string_view path, std::vector<u8>& out, Entry* meta) const {
    if (!IsValidPath(path)) {
        return Status::Fail(Error::Protocol, "invalid path");
    }
    httplib::Request request;
    request.method = "GET";
    request.path = impl->RequestPath(path);
    httplib::Result result;
    const Status sent = SendRequest(*impl->client, request, result, "download");
    if (!sent) {
        return sent;
    }
    if (result->body.size() > MaxDataSize) {
        return Status::Fail(Error::Io, "file too large");
    }
    out.assign(result->body.begin(), result->body.end());
    if (meta != nullptr) {
        meta->path = std::string{path};
        meta->is_dir = false;
        meta->size = out.size();
        const std::string revision = result->get_header_value("ETag");
        if (!revision.empty()) {
            meta->revision = revision.front() == '"' && revision.back() == '"' &&
                                     revision.size() >= 2
                                 ? revision.substr(1, revision.size() - 2)
                                 : revision;
        }
    }
    return Status::Ok();
}

namespace {
Status Mkcol(httplib::Client& client, const std::string& request_path,
             std::string_view what) {
    httplib::Request request;
    request.method = "MKCOL";
    request.path = request_path;
    httplib::Result result;
    try {
        result = client.send(request);
    } catch (const std::exception& e) {
        return Status::Fail(Error::Network, std::string{what} + ": " + e.what());
    }
    if (!result) {
        return Status::Fail(Error::Network,
                            std::string{what} + ": " + httplib::to_string(result.error()));
    }
    if ((result->status >= 200 && result->status < 300) || result->status == 405) {
        return Status::Ok();
    }
    return ClassifyResponse(result, what);
}
}

Status WebdavHost::Upload(std::string_view path, std::span<const u8> data,
                          const Precondition& precondition, Entry* out) {
    if (!IsValidPath(path)) {
        return Status::Fail(Error::Protocol, "invalid path");
    }
    if (precondition.kind != Precondition::Kind::Any) {
        return Status::Fail(Error::Unsupported, "WebDAV cannot replace or create conditionally");
    }

    std::string current;
    size_t start = 0;
    while (true) {
        const size_t slash = path.find('/', start);
        if (slash == std::string_view::npos) {
            break;
        }
        const std::string_view segment = path.substr(start, slash - start);
        if (!current.empty()) {
            current.push_back('/');
        }
        current.append(segment);
        if (!impl->known_directories.contains(current)) {
            const Status created =
                Mkcol(*impl->client, impl->RequestPath(current), "cannot create the remote folder");
            if (!created) {
                return created;
            }
            impl->known_directories.insert(current);
        }
        start = slash + 1;
    }

    httplib::Request request;
    request.method = "PUT";
    request.path = impl->RequestPath(path);
    request.headers = {{"Content-Type", "application/octet-stream"}};
    request.body.assign(data.begin(), data.end());
    httplib::Result result;
    const Status sent = SendRequest(*impl->client, request, result, "upload");
    if (!sent) {
        return sent;
    }
    if (out != nullptr) {
        out->path = std::string{path};
        out->is_dir = false;
        out->size = data.size();
        const std::string revision = result->get_header_value("ETag");
        if (!revision.empty()) {
            out->revision = revision.front() == '"' && revision.back() == '"' &&
                                    revision.size() >= 2
                                ? revision.substr(1, revision.size() - 2)
                                : revision;
        }
    }
    return Status::Ok();
}

Status WebdavHost::Delete(std::string_view path) {
    if (!IsValidPath(path)) {
        return Status::Fail(Error::Protocol, "invalid path");
    }
    httplib::Request request;
    request.method = "DELETE";
    request.path = impl->RequestPath(path);
    httplib::Result result;
    return SendRequest(*impl->client, request, result, "delete");
}

}
