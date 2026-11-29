#include "settings_system.hpp"
#include "settings_file.hpp"
#include "t3_setup.hpp"
#include "flock/json.hpp"
#include "flock/t3_connection.hpp"
#include "flock/types.hpp"

#include <nlohmann/json.hpp>

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace flockv0::app {
namespace {

unsigned portSetting(const Json& value) {
    if (!value.is_number_integer() || value < 1 || value > 65535) throw Conflict("Enter a port from 1 to 65535.");
    return value.get<unsigned>();
}

// 0/8 is "this network" and 127/8 is loopback: no other computer reaches this one there.
bool refusedIpv4(std::uint32_t address) {
    return address >> 24 == 0 || address >> 24 == IN_LOOPBACKNET;
}

// ::/64 holds the unspecified and loopback addresses and every form that embeds an IPv4 address (compatible, mapped,
// translated); nothing in it is routable.
bool refusedIpv6(const in6_addr& address) {
    return std::all_of(address.s6_addr, address.s6_addr + 8, [](unsigned char byte) { return byte == 0; });
}

bool hexDigits(std::string_view text) {
    return std::ranges::all_of(text, [](unsigned char ch) { return std::isxdigit(ch); });
}

bool decimalDigits(std::string_view text) {
    return !text.empty() && std::ranges::all_of(text, [](unsigned char ch) { return std::isdigit(ch); });
}

std::optional<std::uint64_t> ipv4Part(std::string_view part) {
    int base = 10;
    if (part.size() >= 2 && part[0] == '0' && (part[1] == 'x' || part[1] == 'X')) {
        base = 16;
        part.remove_prefix(2);
        if (part.empty()) return 0;
    } else if (part.size() >= 2 && part[0] == '0') {
        base = 8;
        part.remove_prefix(1);
    }
    std::uint64_t value = 0;
    const auto [end, error] = std::from_chars(part.data(), part.data() + part.size(), value, base);
    if (part.empty() || error != std::errc{} || end != part.data() + part.size()) return std::nullopt;
    return value;
}

struct Ipv4Host {
    bool numeric = false;
    std::optional<std::uint32_t> address;
};

// Other computers open this address in a browser, which reads a host that ends in a number as IPv4 by the WHATWG URL
// rules: each part is decimal, octal after a leading 0 or hex after 0x, and the last part fills the remaining bytes.
// getaddrinfo is not used for this because macOS reads 0177.0.0.1 as 177.0.0.1 while a browser opens 127.0.0.1.
Ipv4Host ipv4Host(std::string_view host) {
    std::vector<std::string_view> parts;
    for (std::size_t start = 0;;) {
        const auto dot = host.find('.', start);
        parts.push_back(host.substr(start, dot == host.npos ? host.npos : dot - start));
        if (dot == host.npos) break;
        start = dot + 1;
    }
    if (parts.size() > 1 && parts.back().empty()) parts.pop_back();
    const auto last = parts.back();
    const bool hex = last.size() >= 2 && last[0] == '0' && (last[1] == 'x' || last[1] == 'X') && hexDigits(last.substr(2));
    if (!hex && !decimalDigits(last)) return {};
    if (parts.size() > 4) return {true, std::nullopt};
    std::uint64_t address = 0;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        const auto value = ipv4Part(parts[i]);
        const std::uint64_t limit = i + 1 < parts.size() ? 256 : std::uint64_t{1} << (8 * (5 - parts.size()));
        if (!value || *value >= limit) return {true, std::nullopt};
        address = i + 1 < parts.size() ? address << 8 | *value : address << (8 * (5 - parts.size())) | *value;
    }
    return {true, static_cast<std::uint32_t>(address)};
}

bool reachableFromOtherMachines(std::string_view address) {
    if (address.find(':') != address.npos) {
        in6_addr ip{};
        return inet_pton(AF_INET6, std::string(address).c_str(), &ip) == 1 && !refusedIpv6(ip);
    }
    if (const auto ipv4 = ipv4Host(address); ipv4.numeric) return ipv4.address && !refusedIpv4(*ipv4.address);
    auto name = std::string(address.ends_with('.') ? address.substr(0, address.size() - 1) : address);
    std::ranges::transform(name, name.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
    if (name.empty() || name == "localhost" || name.ends_with(".localhost")) return false;
    addrinfo hints{};
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* found = nullptr;
    // A Tailscale name may not resolve until this computer joins the network, so an unknown name is kept.
    if (getaddrinfo(name.c_str(), nullptr, &hints, &found) != 0) return true;
    bool reachable = true;
    for (auto* entry = found; entry; entry = entry->ai_next) {
        if (entry->ai_family == AF_INET)
            reachable = reachable && !refusedIpv4(ntohl(reinterpret_cast<const sockaddr_in*>(entry->ai_addr)->sin_addr.s_addr));
        else if (entry->ai_family == AF_INET6)
            reachable = reachable && !refusedIpv6(reinterpret_cast<const sockaddr_in6*>(entry->ai_addr)->sin6_addr);
    }
    freeaddrinfo(found);
    return reachable;
}

void validateRemoteAddress(const Json& value) {
    if (value.is_null()) return;
    constexpr auto invalid = "Enter this computer's address on a private network, such as its Tailscale IP or name.";
    if (!value.is_string()) throw Conflict(invalid);
    const auto& address = value.get_ref<const std::string&>();
    if (address.empty() || address.size() > 253 ||
        address.find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789.-:") != address.npos)
        throw Conflict(invalid);
    if (!reachableFromOtherMachines(address)) throw Conflict(invalid);
}

void validate(const Json& settings) {
    if (!settings.is_object()) throw Conflict("Invalid saved system settings.");
    for (const auto& [key, value] : settings.items()) {
        if (key == "port" || key == "previousPort") {
            if (!value.is_null()) (void)portSetting(value);
        } else if (key == "remoteAddress") {
            validateRemoteAddress(value);
        } else
            throw Conflict("Unknown system setting.");
    }
}

}

SettingsSystem::SettingsSystem(const std::filesystem::path& home, std::optional<unsigned> cliPort)
    : file_(home / "system-settings.json"), cliPort_(cliPort), saved_(readSettingsFile(file_)) {
    validate(saved_);
    startupPortSetting_ = saved_.value("port", Json(nullptr));
    const auto remoteAddress = saved_.value("remoteAddress", Json(nullptr));
    if (!remoteAddress.is_null()) activeRemoteAddress_ = remoteAddress.get<std::string>();
}

unsigned SettingsSystem::startupPort(unsigned t3Port) const {
    std::lock_guard lock(mutex_);
    if (cliPort_) {
        if (t3Port && *cliPort_ != t3Port)
            throw Conflict("Flock Session tools use the saved Web port " + std::to_string(t3Port) +
                           ". Omit --port or change the port in Flock settings.");
        return *cliPort_;
    }
    const auto port = saved_.value("port", Json(nullptr));
    return port.is_null() ? t3Port : port.get<unsigned>();
}

unsigned SettingsSystem::t3CliPort(unsigned requestedPort, unsigned t3Port) const {
    std::lock_guard lock(mutex_);
    const auto setting = saved_.value("port", Json(nullptr));
    const auto preferred = setting.is_null() ? 0u : setting.get<unsigned>();
    if (preferred && requestedPort && requestedPort != preferred)
        throw Conflict("Flock System settings select Web port " + std::to_string(preferred) +
                       ". Change the port in Flock settings before connecting T3.");
    if (requestedPort) return requestedPort;
    if (preferred) return preferred;
    return t3Port ? t3Port : 4173;
}

std::optional<unsigned> SettingsSystem::recoveryPort(unsigned t3Port) const {
    std::lock_guard lock(mutex_);
    const auto port = saved_.value("port", Json(nullptr));
    if (cliPort_ || port.is_null() || port == t3Port) return {};
    if (t3Port) return t3Port;
    const auto previous = saved_.value("previousPort", Json(nullptr));
    return previous.is_null() || previous == port ? 0 : previous.get<unsigned>();
}

void SettingsSystem::listenerStarted(unsigned port) {
    std::lock_guard lock(mutex_);
    activePort_ = port;
}

Json SettingsSystem::viewLocked(unsigned t3Port) const {
    const auto activePort = activePort_ ? Json(*activePort_) : Json(nullptr);
    const auto savedPort = saved_.value("port", Json(nullptr));
    const auto nextPort = cliPort_.value_or(savedPort.is_null() ? t3Port : savedPort.get<unsigned>());
    const bool pendingPort = !cliPort_ && (nextPort ? nextPort != activePort_.value_or(0) : !startupPortSetting_.is_null());
    const auto activeRemote = activeRemoteAddress_ ? Json(*activeRemoteAddress_) : Json(nullptr);
    const auto nextRemote = saved_.value("remoteAddress", Json(nullptr));
    return {{"active", {{"port", activePort}, {"remoteAddress", activeRemote}}},
            {"saved", {{"port", savedPort}, {"remoteAddress", nextRemote}}},
            {"next", {{"port", nextPort ? Json(nextPort) : Json(nullptr)}, {"remoteAddress", nextRemote}}},
            {"overrides", {{"port", cliPort_.has_value()}, {"remoteAddress", false}}},
            {"pending", {{"port", pendingPort}, {"remoteAddress", nextRemote != activeRemote}}}};
}

Json SettingsSystem::view(unsigned t3Port) const {
    std::lock_guard lock(mutex_);
    return viewLocked(t3Port);
}

Json SettingsSystem::change(const Json& patch, unsigned t3Port) {
    if (!patch.is_object() || patch.empty()) throw Conflict("Select a system setting to change.");
    std::lock_guard lock(mutex_);
    auto next = saved_;
    for (const auto& [key, value] : patch.items()) {
        if (key == "port") {
            if (cliPort_) throw Conflict("The startup command sets the current port.");
            if (!value.is_null()) (void)portSetting(value);
            if (next.value("port", Json(nullptr)) != value && activePort_) next["previousPort"] = *activePort_;
        } else if (key == "remoteAddress") {
            validateRemoteAddress(value);
        } else
            throw Conflict("Unknown system setting.");
        if (value.is_null())
            next.erase(key);
        else
            next[key] = value;
    }
    if (next != saved_) {
        writeSettingsFile(file_, next);
        saved_ = std::move(next);
    }
    return viewLocked(t3Port);
}

void rebindT3Port(Store& store, unsigned port) {
    T3Connections connections(store);
    const auto previous = connections.port();
    if (!previous || previous == port) return;
    const T3SetupLock setup;
    configureT3Providers(
        "http://127.0.0.1:" + std::to_string(port) + "/mcp/flock",
        [&](const InstallT3Provider& install) { connections.rebindPort(port, install); },
        [&](std::string_view token) { return connections.ownsBearer(token); });
}

}
