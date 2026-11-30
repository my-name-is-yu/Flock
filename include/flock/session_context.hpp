#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>

namespace flockv0 {
template <typename Version> struct SessionContextSection {
    Version version;
    std::string section;
    std::size_t excerptBytes;
};

using SessionRole = SessionContextSection<std::string>;
using SessionMemory = SessionContextSection<std::int64_t>;

// The Bot's role and memory excerpts that lead a new Session's prompt.
struct SessionContext {
    std::optional<SessionRole> role;
    std::optional<SessionMemory> memory;
};
}
