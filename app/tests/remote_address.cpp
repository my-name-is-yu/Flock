#include "../settings_system.hpp"
#include "../../tests/property.hpp"
#include "flock/types.hpp"

#include <nlohmann/json.hpp>

#include <array>
#include <cstdint>
#include <exception>
#include <iomanip>
#include <iostream>
#include <optional>
#include <sstream>
#include <string>
#include <vector>

using namespace flockv0;
using flockv0::test::check;
using flockv0::test::forAll;
using flockv0::test::Gen;
using flockv0::test::TemporaryDirectory;

namespace {
// Regression property for 76dd381 and 6d8d719: the address for other computers was compared as text, so spellings of a
// loopback or wildcard address such as 127.1, 0x7f.0.0.1, 2130706433 or ::ffff:127.0.0.1 were saved. Every spelling a
// browser reads as 0/8 or 127/8, every address in ::/64 and every name for localhost must be refused, and routable
// private addresses kept.
std::string ipv4Spelling(Gen& gen, std::uint32_t address) {
    const auto part = [&](std::uint32_t value) {
        switch (gen.range(0, 2)) {
        case 0: return std::to_string(value);
        case 1: {
            std::ostringstream hex;
            hex << (gen.chance(0.5) ? "0x" : "0X") << std::hex << (gen.chance(0.5) ? std::uppercase : std::nouppercase) << value;
            return hex.str();
        }
        default: {
            std::ostringstream octal;
            octal << '0' << std::oct << value;
            return octal.str();
        }
        }
    };
    const std::uint32_t a = address >> 24, b = (address >> 16) & 255, c = (address >> 8) & 255, d = address & 255;
    switch (gen.range(0, 3)) {
    case 0: return part(a) + "." + part(b) + "." + part(c) + "." + part(d);
    case 1: return part(a) + "." + part(b) + "." + part(address & 0xffff);
    case 2: return part(a) + "." + part(address & 0xffffff);
    default: return part(address);
    }
}

std::string ipv6Spelling(Gen& gen, std::array<std::uint16_t, 8> groups, bool dottedTail = false) {
    std::vector<std::string> parts;
    for (std::size_t i = 0; i < (dottedTail ? 6u : 8u); ++i) {
        std::ostringstream group;
        group << std::hex << (gen.chance(0.5) ? std::uppercase : std::nouppercase);
        if (gen.chance(0.3)) group << std::setw(4) << std::setfill('0');
        group << groups[i];
        parts.push_back(group.str());
    }
    if (dottedTail)
        parts.push_back(std::to_string(groups[6] >> 8) + "." + std::to_string(groups[6] & 255) + "." + std::to_string(groups[7] >> 8) +
                        "." + std::to_string(groups[7] & 255));
    // Compress one run of zero groups with "::" when there is one, as any spelling may.
    std::size_t best = 0, bestLength = 0;
    for (std::size_t i = 0; i < parts.size();) {
        std::size_t j = i;
        while (j < parts.size() && parts[j].find_first_not_of('0') == std::string::npos) ++j;
        if (j - i > bestLength) best = i, bestLength = j - i;
        i = j == i ? i + 1 : j;
    }
    std::string result;
    if (bestLength > 0 && gen.chance(0.8)) {
        for (std::size_t i = 0; i < best; ++i) result += (i ? ":" : "") + parts[i];
        result += "::";
        for (std::size_t i = best + bestLength; i < parts.size(); ++i) result += (i > best + bestLength ? ":" : "") + parts[i];
        return result;
    }
    for (std::size_t i = 0; i < parts.size(); ++i) result += (i ? ":" : "") + parts[i];
    return result;
}

void remoteAddressRefusesEveryLoopbackSpelling() {
    TemporaryDirectory temp;
    app::SettingsSystem settings(temp.path, std::nullopt);
    const auto accepted = [&](const std::string& address) {
        try {
            settings.change({{"remoteAddress", address}}, 0);
            return true;
        } catch (const Conflict&) {
            return false;
        }
    };
    forAll("remote address refuses loopback spellings", 1500, [&](Gen& gen) {
        std::string address;
        const auto v4 = static_cast<std::uint32_t>(gen.range(0, 0xffffffffLL));
        const auto high = static_cast<std::uint16_t>(v4 >> 16), low = static_cast<std::uint16_t>(v4);
        switch (gen.range(0, 7)) {
        case 0: address = ipv4Spelling(gen, 0x7f000000u | (v4 & 0xffffff)); break;
        case 1: address = ipv4Spelling(gen, v4 & 0xffffff); break; // 0/8
        case 2: address = ipv6Spelling(gen, {0, 0, 0, 0, 0, 0, 0, static_cast<std::uint16_t>(gen.range(0, 1))}); break;
        case 3: address = ipv6Spelling(gen, {0, 0, 0, 0, 0, 0xffff, high, low}, gen.chance(0.5)); break; // mapped
        case 4: address = ipv6Spelling(gen, {0, 0, 0, 0, 0, 0, high, low}, gen.chance(0.5)); break;      // compatible
        case 5: address = ipv6Spelling(gen, {0, 0, 0, 0, 0xffff, 0, high, low}, gen.chance(0.5)); break; // translated
        case 6: address = ipv4Spelling(gen, 0x7f000000u | (v4 & 0xffffff)) + "."; break;
        default: {
            static const std::vector<std::string> names = {"localhost", "LocalHost", "localhost.", "mini.localhost", "MINI.LOCALHOST."};
            address = gen.pick(names);
            break;
        }
        }
        gen.note("address", address);
        check(!accepted(address), "An address no other computer can reach was saved as the address for other computers");
    });
    forAll("remote address keeps private addresses", 500, [&](Gen& gen) {
        std::string address;
        switch (gen.range(0, 3)) {
        case 0: address = ipv4Spelling(gen, 0x64400000u | static_cast<std::uint32_t>(gen.range(0, 0x3fffff))); break; // 100.64/10
        case 1: address = ipv4Spelling(gen, 0x0a000000u | static_cast<std::uint32_t>(gen.range(0, 0xffffff))); break; // 10/8
        case 2: address = ipv4Spelling(gen, 0xc0a80000u | static_cast<std::uint32_t>(gen.range(0, 0xffff))); break;   // 192.168/16
        default: {
            std::array<std::uint16_t, 8> groups{0xfd7a, 0x115c, 0xa1e0};
            for (std::size_t i = 3; i < 8; ++i) groups[i] = static_cast<std::uint16_t>(gen.range(0, 0xffff));
            address = ipv6Spelling(gen, groups);
            break;
        }
        }
        gen.note("address", address);
        check(accepted(address), "A routable private address was refused");
    });
    // A browser cannot open these hosts, so they are refused; a name that does not resolve yet may be a Tailscale name.
    for (const auto* address : {"256.0.0.1", "1.2.3.4.5", "1..2", "0x100000000", "1.2.3.4.0x", "::g"})
        check(!accepted(address), std::string("An address no browser opens was saved: ") + address);
    check(accepted("mini.example.ts.net") && accepted("0x0a.1.2.3"), "A reachable spelling was refused");
}

}

int main() {
    try {
        remoteAddressRefusesEveryLoopbackSpelling();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
