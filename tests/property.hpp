#pragma once

#include "support.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <iostream>
#include <random>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

// A small property-test helper: a seeded generator, a loop that runs a property on many generated inputs, and a
// failure report that names the property, the case and the seed so that the case can be replayed.
//
// The default seed is fixed so that the test suite stays deterministic. Environment variables:
//   FLOCK_PROPERTY_SEED=<number>   explores with another base seed
//   FLOCK_PROPERTY_SCALE=<percent> runs more (or fewer) cases than each property's default
//   FLOCK_PROPERTY_REPLAY=<number> runs only the case with this seed, as printed in a failure report
//   FLOCK_PROPERTY_ONLY=<name>     runs only the property with this name
namespace flockv0::test {
class Gen {
public:
    explicit Gen(std::uint64_t seed) : random_(seed) {}

    // A value in [low, high].
    std::int64_t range(std::int64_t low, std::int64_t high) { return std::uniform_int_distribution<std::int64_t>(low, high)(random_); }
    std::size_t size(std::size_t high) { return static_cast<std::size_t>(range(0, static_cast<std::int64_t>(high))); }
    bool chance(double probability) { return std::bernoulli_distribution(probability)(random_); }
    unsigned char byte() { return static_cast<unsigned char>(range(0, 255)); }

    std::string bytes(std::size_t maxSize) {
        std::string result(size(maxSize), '\0');
        for (auto& ch : result) ch = static_cast<char>(byte());
        return result;
    }

    std::string from(std::string_view alphabet, std::size_t maxSize) {
        std::string result(size(maxSize), '\0');
        for (auto& ch : result) ch = alphabet[size(alphabet.size() - 1)];
        return result;
    }

    // Joins generated parts so that a property can mix structured fragments with noise.
    template <typename Part> std::string join(std::size_t maxParts, Part part) {
        std::string result;
        for (auto count = size(maxParts); count > 0; --count) result += part(*this);
        return result;
    }

    template <typename T> const T& pick(const std::vector<T>& values) { return values.at(size(values.size() - 1)); }
    template <typename T, std::size_t N> const T& pick(const T (&values)[N]) { return values[size(N - 1)]; }

    // Records what the current case generated; the notes are printed when the case fails.
    void note(std::string_view label, std::string_view value) { notes_.push_back(std::string(label) + " = " + printable(value)); }
    const std::vector<std::string>& notes() const { return notes_; }

    static std::string printable(std::string_view value) {
        constexpr std::string_view digits = "0123456789abcdef";
        std::string result = "\"";
        for (const unsigned char ch : value) {
            if (ch == '\\' || ch == '"') {
                result += '\\';
                result += static_cast<char>(ch);
            } else if (ch >= 0x20 && ch < 0x7f)
                result += static_cast<char>(ch);
            else {
                result += "\\x";
                result += digits[ch >> 4];
                result += digits[ch & 15];
            }
        }
        return result + "\"";
    }
private:
    std::mt19937_64 random_;
    std::vector<std::string> notes_;
};

inline std::uint64_t propertyEnvironment(const char* name, std::uint64_t fallback) {
    const char* value = std::getenv(name);
    if (!value || !*value) return fallback;
    char* end = nullptr;
    const auto parsed = std::strtoull(value, &end, 0);
    if (*end) throw std::invalid_argument(std::string(name) + " must be a number");
    return parsed;
}

// Runs `property(gen)` for `runs` generated cases. The property fails a case by throwing; the report names the
// property, the case's seed and the notes the case recorded.
template <typename Property> void forAll(std::string_view name, std::uint64_t runs, Property property) {
    if (const char* only = std::getenv("FLOCK_PROPERTY_ONLY"); only && *only && name != only) return;
    const auto base = propertyEnvironment("FLOCK_PROPERTY_SEED", 0x466c6f636bULL);
    const auto scale = propertyEnvironment("FLOCK_PROPERTY_SCALE", 100);
    const auto replay = std::getenv("FLOCK_PROPERTY_REPLAY") != nullptr;
    const auto total = replay ? 1 : std::max<std::uint64_t>(1, runs * scale / 100);
    for (std::uint64_t index = 0; index < total; ++index) {
        // Each case has its own seed so that a failing case can be replayed on its own.
        const auto seed = replay ? propertyEnvironment("FLOCK_PROPERTY_REPLAY", 0) : std::mt19937_64(base + index)();
        Gen gen(seed);
        try {
            property(gen);
        } catch (const std::exception& error) {
            std::string report = "Property \"" + std::string(name) + "\" failed on case " + std::to_string(index) +
                                 " (replay with FLOCK_PROPERTY_REPLAY=" + std::to_string(seed) + "): " + error.what();
            for (const auto& note : gen.notes()) report += "\n  " + note;
            throw std::logic_error(report);
        }
    }
}
}
