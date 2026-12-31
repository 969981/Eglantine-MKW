// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include "core/cloud/host.h"

namespace Core::Cloud {

namespace {
constexpr size_t MaxPathLength = 1024;
constexpr size_t MaxSegmentLength = 255;
}

const char* ToString(Error error) {
    switch (error) {
    case Error::None:
        return "ok";
    case Error::Unsupported:
        return "unsupported";
    case Error::NotFound:
        return "not found";
    case Error::PreconditionFailed:
        return "precondition failed";
    case Error::Auth:
        return "authentication failed";
    case Error::Network:
        return "network error";
    case Error::Io:
        return "i/o error";
    case Error::Protocol:
        return "protocol error";
    }
    return "unknown";
}

Status Status::Ok() {
    return {};
}

Status Status::Fail(Error error, std::string message) {
    return Status{error, std::move(message)};
}

bool IsValidPath(std::string_view path) {
    if (path.empty() || path.size() > MaxPathLength) {
        return false;
    }
    if (path.front() == '/' || path.back() == '/') {
        return false;
    }

    size_t start = 0;
    while (true) {
        const size_t slash = path.find('/', start);
        const std::string_view segment = path.substr(
            start, slash == std::string_view::npos ? std::string_view::npos : slash - start);

        if (segment.empty() || segment.size() > MaxSegmentLength || segment == "." ||
            segment == "..") {
            return false;
        }

        if (segment.front() == ' ' || segment.back() == ' ' || segment.back() == '.') {
            return false;
        }
        for (const char c : segment) {
            const auto value = static_cast<unsigned char>(c);
            if (value < 0x20 || value == 0x7F) {
                return false;
            }
            switch (c) {
            case '\\':
            case ':':
            case '*':
            case '?':
            case '"':
            case '<':
            case '>':
            case '|':
                return false;
            default:
                break;
            }
        }

        if (slash == std::string_view::npos) {
            return true;
        }
        start = slash + 1;
    }
}

std::string JoinPath(std::string_view prefix, std::string_view name) {
    if (prefix.empty()) {
        return std::string{name};
    }
    return std::string{prefix} + '/' + std::string{name};
}

}
