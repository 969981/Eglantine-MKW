// SPDX-FileCopyrightText: Copyright 2026 Eglantine Emulator Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "common/common_types.h"

namespace Core::Cloud {


enum class Error {
    None,
    Unsupported,
    NotFound,
    PreconditionFailed,
    Auth,
    Network,
    Io,
    Protocol,
};

const char* ToString(Error error);


struct Status {
    Error error{Error::None};
    std::string message{};

    [[nodiscard]] static Status Ok();
    [[nodiscard]] static Status Fail(Error error, std::string message = {});

    [[nodiscard]] explicit operator bool() const noexcept {
        return error == Error::None;
    }
};


struct Entry {
    std::string path{};
    bool is_dir{};
    u64 size{};


    std::optional<s64> host_time{};

    std::optional<std::string> revision{};
};

struct Precondition {
    enum class Kind {
        Any,
        Absent,
        Match,
    };

    Kind kind{Kind::Any};
    std::string revision{};
};



class Host {
public:
    virtual ~Host() = default;

    virtual std::string Name() const = 0;



    virtual bool SupportsPreconditions() const noexcept {
        return false;
    }


    virtual std::optional<s64> HostUtc() const {
        return std::nullopt;
    }

    virtual Status Stat(std::string_view path, Entry& out) const = 0;



    virtual Status List(std::string_view prefix, std::vector<Entry>& out) const = 0;

    virtual Status Download(std::string_view path, std::vector<u8>& out,
                            Entry* meta = nullptr) const = 0;

    virtual Status Upload(std::string_view path, std::span<const u8> data,
                          const Precondition& precondition = {}, Entry* out = nullptr) = 0;

    virtual Status Delete(std::string_view path) = 0;
};




[[nodiscard]] bool IsValidPath(std::string_view path);

[[nodiscard]] std::string JoinPath(std::string_view prefix, std::string_view name);

}
