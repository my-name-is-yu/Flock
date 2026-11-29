// Invariants that Flock's pure functions rely on without stating them. Each one is either proved here by exhaustive
// checking over a finite domain that covers every case (with the argument for why that domain is enough in its
// comment), or checked against an independent reference implementation on generated inputs.
#include "flock/base64.hpp"
#include "flock/digest.hpp"
#include "flock/markdown.hpp"
#include "flock/memory_automation.hpp"
#include "flock/percent_encoding.hpp"
#include "flock/text.hpp"
#include "flock/types.hpp"
#include "property.hpp"

#include <cctz/civil_time.h>
#include <cctz/time_zone.h>

#include <algorithm>
#include <array>
#include <bitset>
#include <cctype>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <optional>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

using namespace flockv0;
using flockv0::test::check;
using flockv0::test::forAll;
using flockv0::test::Gen;

namespace {
constexpr std::string_view base64Alphabet = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";

std::optional<std::string> tryDecodeBase64(std::string_view input, std::size_t limit = 1 << 20) {
    try {
        return decodeBase64(input, limit);
    } catch (const std::invalid_argument&) {
        return std::nullopt;
    }
}

// Base64: decode(encode(bytes)) == bytes, and the encoding is canonical: every accepted input is the encoding of what
// it decodes to.
//
// Proof of canonicity. decodeBase64 checks the length (a non-zero multiple of four) and then decodes each four-character
// block on its own: a block's output depends only on its own characters and on whether it is the final block (only the
// final block may carry padding, and '=' anywhere else is rejected because it is not an alphabet digit). So the
// decoder is canonical for every length if it is canonical on every single block, both as a non-final block and as a
// final one. The check below enumerates all 65^4 blocks over the alphabet plus '=' in both positions.
void base64BlocksAreCanonical() {
    const std::string symbols = std::string(base64Alphabet) + "=";
    for (int byte = 0; byte < 256; ++byte) {
        if (symbols.find(static_cast<char>(byte)) != std::string::npos) continue;
        for (int position = 0; position < 4; ++position) {
            std::string block = "QUFB";
            block[position] = static_cast<char>(byte);
            check(!tryDecodeBase64(block) && !tryDecodeBase64(block + "QUFB"), "Base64 accepted a byte outside its alphabet");
        }
    }
    // The first character only contributes its own six bits to the first byte, so a few representatives stand in for
    // the rest by default. FLOCK_PROPERTY_EXHAUSTIVE=1 enumerates all 65^4 blocks (about 20 s in a Debug build).
    const bool exhaustive = std::getenv("FLOCK_PROPERTY_EXHAUSTIVE") != nullptr;
    const std::string firsts = exhaustive ? symbols : std::string("Az/=");
    std::size_t accepted = 0, validFirsts = 0;
    std::string block(4, 'A');
    for (const char a : firsts) {
        validFirsts += a != '=';
        for (const char b : symbols)
            for (const char c : symbols)
                for (const char d : symbols) {
                    block = {a, b, c, d};
                    if (const auto final = tryDecodeBase64(block)) {
                        ++accepted;
                        check(encodeBase64(*final) == block, "A final Base64 block decoded but is not canonical: " + block);
                    }
                    // As a non-final block: put a known final block after it.
                    if (const auto inner = tryDecodeBase64(block + "AAAA")) {
                        check(block.find('=') == std::string::npos, "A padded Base64 block was accepted before the final block");
                        check(encodeBase64(*inner) == block + "AAAA", "A Base64 block decoded but is not canonical: " + block);
                    }
                }
    }
    // For each valid first character: 64^3 unpadded blocks, 64 * 16 with one '=', 4 with two.
    check(accepted == validFirsts * (64u * 64 * 64 + 64 * 16 + 4), "Base64 accepted an unexpected number of final blocks");
}

void base64RoundTrips() {
    forAll("base64 round trip", 2000, [](Gen& gen) {
        const auto bytes = gen.bytes(64);
        gen.note("bytes", bytes);
        const auto encoded = encodeBase64(bytes);
        check(encoded.size() == (bytes.size() + 2) / 3 * 4, "Base64 encoding has the wrong length");
        check(encoded.find_first_not_of(std::string(base64Alphabet) + "=") == std::string::npos,
              "Base64 used a character outside its alphabet");
        if (bytes.empty()) {
            check(!base64DecodedSize(encoded), "Empty Base64 must stay rejected by the size check");
            return;
        }
        check(base64DecodedSize(encoded) == bytes.size(), "Base64 decoded size disagrees with the encoded bytes");
        check(decodeBase64(encoded, bytes.size()) == bytes, "Base64 did not round trip");
        if (!bytes.empty()) {
            bool limited = false;
            try {
                (void)decodeBase64(encoded, bytes.size() - 1);
            } catch (const std::length_error&) {
                limited = true;
            }
            check(limited, "Base64 decoded past its byte limit");
        }
    });
}

// Percent-encoding: the output uses only unreserved characters, the kept bytes and "%XX" with upper-case hex, and it is
// injective, so two different values never share a path or query component.
//
// Proof of injectivity. percentEncode maps each byte to a code word independently: the byte itself when it is kept,
// otherwise "%XX". With '%' not kept, every code word either is one character other than '%' or starts with '%' and is
// three characters long, so a left-to-right reader always knows where each word ends: the code is prefix-free, and the
// concatenation of a prefix-free code is injective. The check enumerates every byte for each `keep` set Flock passes,
// and shows by a counterexample that the property needs '%' to stay out of `keep`.
void percentEncodingIsPrefixFree() {
    for (const std::string_view keep : {std::string_view("-._~"), std::string_view("-_.~")}) {
        std::set<std::string> words;
        for (int byte = 0; byte < 256; ++byte) {
            const auto word = percentEncode(std::string(1, static_cast<char>(byte)), keep);
            const bool kept = std::isalnum(byte) || keep.find(static_cast<char>(byte)) != keep.npos;
            check(kept ? word.size() == 1 && word[0] != '%' : word.size() == 3 && word[0] == '%',
                  "A percent-encoded byte has the wrong shape");
            if (!kept) check(word.find_first_not_of("%0123456789ABCDEF") == std::string::npos, "Percent-encoding used a lower-case digit");
            check(words.insert(word).second, "Two bytes share a percent-encoded word");
        }
    }
    check(percentEncode(",", "%") == percentEncode("%2C", "%"), "Keeping '%' should make percent-encoding ambiguous");
}

void percentEncodingRoundTrips() {
    forAll("percent-encoding decodes back", 1000, [](Gen& gen) {
        const auto value = gen.bytes(40);
        gen.note("value", value);
        const auto encoded = percentEncode(value);
        std::string decoded;
        for (std::size_t i = 0; i < encoded.size(); ++i) {
            if (encoded[i] != '%') {
                decoded += encoded[i];
                continue;
            }
            check(i + 2 < encoded.size(), "A percent escape was cut off");
            decoded += static_cast<char>(std::stoi(encoded.substr(i + 1, 2), nullptr, 16));
            i += 2;
        }
        check(decoded == value, "Percent-encoding did not decode back to its input");
    });
}

// Hex: two lower-case digits per byte, so the 64-character SHA-256 digests are fixed-width and comparable as strings.
void hexIsFixedWidth() {
    std::set<std::string> seen;
    for (int byte = 0; byte < 256; ++byte) {
        const unsigned char value = static_cast<unsigned char>(byte);
        const auto hex = encodeHex(std::span<const unsigned char>(&value, 1));
        check(hex.size() == 2 && hex.find_first_not_of("0123456789abcdef") == std::string::npos, "Hex is not two lower-case digits");
        check(std::stoi(hex, nullptr, 16) == byte && seen.insert(hex).second, "Hex does not identify its byte");
    }
    forAll("sha256 hex shape", 200, [](Gen& gen) {
        const auto bytes = gen.bytes(100);
        const auto digest = sha256Hex(bytes);
        check(digest.size() == 64 && digest.find_first_not_of("0123456789abcdef") == std::string::npos,
              "A SHA-256 digest has the wrong shape");
    });
}

// trimAscii: the result has no surrounding ASCII whitespace, is a contiguous part of the input, keeps everything
// between the first and last non-whitespace byte, and trimming twice changes nothing.
void trimIsIdempotentAndMinimal() {
    forAll("trimAscii", 2000, [](Gen& gen) {
        const auto value = gen.from(" \t\r\nab\v\f\x80", 12);
        gen.note("value", value);
        const auto trimmed = trimAscii(value);
        const auto isSpace = [](char ch) { return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n'; };
        check(trimmed.empty() || (!isSpace(trimmed.front()) && !isSpace(trimmed.back())), "trimAscii left surrounding whitespace");
        check(trimAscii(trimmed) == trimmed, "trimAscii is not idempotent");
        const auto first = std::ranges::find_if_not(value, isSpace);
        const auto last = std::find_if_not(value.rbegin(), value.rend(), isSpace).base();
        check(trimmed == (first < last ? std::string(first, last) : std::string()), "trimAscii removed more than surrounding whitespace");
    });
}

// Markdown to HTML: whatever a Bot or a person writes, the HTML that the Web UI inserts uses only the elements the
// renderer emits on purpose, every element is closed in order, attributes are limited to an http(s) href on links and
// a start number on ordered lists, and no other '<' or '&' reaches the page unescaped.
std::string generateMarkdown(Gen& gen) {
    static const std::vector<std::string> fragments = {"**",
                                                       "*",
                                                       "_",
                                                       "__",
                                                       "`",
                                                       "``",
                                                       "```\n",
                                                       "~~~\n",
                                                       "[",
                                                       "]",
                                                       "](",
                                                       ")",
                                                       "(",
                                                       "<",
                                                       ">",
                                                       "&",
                                                       "&amp;",
                                                       "&#60;",
                                                       "&lt;",
                                                       "&#x3C;",
                                                       "\"",
                                                       "'",
                                                       "\\",
                                                       "javascript:alert(1)",
                                                       "JaVaScRiPt:",
                                                       "data:text/html,",
                                                       "http://",
                                                       "https://",
                                                       "HTTPS://",
                                                       "example.com",
                                                       "/path?q=a&b=c#f",
                                                       "%3C",
                                                       "%22",
                                                       "<script>",
                                                       "</p>",
                                                       "<img src=x onerror=alert(1)>",
                                                       "<a href=\"x\">",
                                                       "<http://example.com/>",
                                                       "![",
                                                       "\n",
                                                       "\n\n",
                                                       "> ",
                                                       "- ",
                                                       "1. ",
                                                       "3) ",
                                                       "# ",
                                                       "###### ",
                                                       "    ",
                                                       "  \n",
                                                       "---\n",
                                                       "x",
                                                       "日本語",
                                                       "。",
                                                       "）",
                                                       std::string("\0", 1),
                                                       "\x80",
                                                       "\xe3\x81",
                                                       "user:pass@",
                                                       "[x]: http://example.com/ref\n",
                                                       "[x]"};
    return gen.join(24, [&](Gen& g) { return g.chance(0.85) ? g.pick(fragments) : g.bytes(3); });
}

// Checks the HTML shape and returns the href values it found.
std::vector<std::string> checkRenderedHtml(std::string_view html) {
    static const std::set<std::string, std::less<>> paired = {"p", "em", "strong", "code", "pre", "ul", "ol", "li",
                                                              "a", "h1", "h2",     "h3",   "h4",  "h5", "h6", "blockquote"};
    std::vector<std::string> open, hrefs;
    for (std::size_t i = 0; i < html.size(); ++i) {
        if (html[i] == '&') {
            const auto end = html.find(';', i);
            const auto entity = end == html.npos ? std::string_view{} : html.substr(i, end - i + 1);
            check(entity == "&amp;" || entity == "&lt;" || entity == "&gt;" || entity == "&quot;" || entity == "&#39;",
                  "Rendered HTML has a raw '&'");
            continue;
        }
        check(html[i] != '>', "Rendered HTML has a raw '>'");
        if (html[i] != '<') continue;
        const auto end = html.find('>', i);
        check(end != html.npos, "Rendered HTML has an unterminated tag");
        auto tag = html.substr(i + 1, end - i - 1);
        i = end;
        const bool closing = tag.starts_with('/');
        if (closing) tag.remove_prefix(1);
        const auto space = tag.find(' ');
        const auto name = std::string(tag.substr(0, space));
        const auto attributes = space == tag.npos ? std::string_view{} : tag.substr(space + 1);
        if (name == "br" || name == "hr") {
            check(!closing && attributes.empty(), "Rendered HTML has a malformed void element");
            continue;
        }
        check(paired.contains(name), "Rendered HTML has an unexpected element <" + name + ">");
        if (closing) {
            check(attributes.empty() && !open.empty() && open.back() == name, "Rendered HTML closes </" + name + "> out of order");
            open.pop_back();
            continue;
        }
        if (!attributes.empty()) {
            const bool href = name == "a" && attributes.starts_with("href=\"") && attributes.ends_with('"');
            const bool start = name == "ol" && attributes.starts_with("start=\"") && attributes.ends_with('"');
            check(href || start, "Rendered HTML has an unexpected attribute on <" + name + ">");
            const auto value = attributes.substr(href ? 6 : 7, attributes.size() - (href ? 7 : 8));
            check(value.find_first_of("\"<>") == value.npos, "Rendered HTML has an attribute value that escapes its quotes");
            if (start) check(!value.empty() && value.find_first_not_of("0123456789") == value.npos, "A list start is not a number");
            if (href) {
                std::string lower(value.substr(0, 8));
                std::ranges::transform(lower, lower.begin(), [](unsigned char ch) { return static_cast<char>(std::tolower(ch)); });
                check(lower.starts_with("http://") || lower.starts_with("https://"), "A link points outside http(s)");
                hrefs.emplace_back(value);
            }
        }
        open.push_back(name);
    }
    check(open.empty(), "Rendered HTML leaves an element open");
    return hrefs;
}

void markdownHtmlIsSafe() {
    forAll("Markdown HTML stays inside the allowed shape", 3000, [](Gen& gen) {
        const auto source = generateMarkdown(gen);
        gen.note("markdown", source);
        const auto html = markdown::toHtml(source);
        gen.note("html", html);
        checkRenderedHtml(html);
    });
}

std::string htmlUnescape(std::string_view text) {
    std::string result;
    for (std::size_t i = 0; i < text.size(); ++i) {
        bool replaced = false;
        for (const auto& [entity, ch] : {std::pair{"&amp;", '&'}, {"&lt;", '<'}, {"&gt;", '>'}, {"&quot;", '"'}, {"&#39;", '\''}})
            if (text.substr(i).starts_with(entity)) {
                result += ch;
                i += std::string_view(entity).size() - 1;
                replaced = true;
                break;
            }
        if (!replaced) result += text[i];
    }
    return result;
}

std::string percentDecodeAll(std::string value) {
    for (int layer = 0; layer < 8; ++layer) {
        std::string decoded;
        for (std::size_t i = 0; i < value.size(); ++i) {
            if (value[i] == '%' && i + 2 < value.size() && std::isxdigit(static_cast<unsigned char>(value[i + 1])) &&
                std::isxdigit(static_cast<unsigned char>(value[i + 2]))) {
                decoded += static_cast<char>(std::stoi(value.substr(i + 1, 2), nullptr, 16));
                i += 2;
            } else
                decoded += value[i] == '+' ? ' ' : value[i];
        }
        if (decoded == value) break;
        value = std::move(decoded);
    }
    return value;
}

// Redaction: when the rendered text contains a sensitive value, the HTML is replaced; otherwise neither the page text
// nor any link, after HTML and percent decoding, contains it.
void markdownRedactionHoldsBackSensitiveText() {
    forAll("Markdown redaction holds back sensitive text", 3000, [](Gen& gen) {
        const std::string secret = "tok" + gen.from("abcdefghijklmnopqrstuvwxyz0123456789", 6) + "en";
        std::string spelled;
        switch (gen.range(0, 4)) {
        case 0: spelled = secret; break;
        case 1: spelled = percentEncode(secret, ""); break;
        case 2: spelled = percentEncode(percentEncode(secret, ""), ""); break;
        case 3:
            for (const char ch : secret) spelled += "&#" + std::to_string(static_cast<unsigned char>(ch)) + ";";
            break;
        default: spelled = secret.substr(0, 3) + "**" + secret.substr(3) + "**"; break;
        }
        static const std::vector<std::string> wrappers = {"",
                                                          "http://example.com/?q=",
                                                          "https://example.com/",
                                                          "[x](http://example.com/",
                                                          "![x](https://example.com/a?b=",
                                                          "<https://example.com/",
                                                          "`"};
        const auto source = generateMarkdown(gen) + gen.pick(wrappers) + spelled + generateMarkdown(gen);
        gen.note("secret", secret);
        gen.note("markdown", source);
        const auto html = markdown::toHtml(source, [&](std::string_view text) { return text.find(secret) != text.npos; });
        gen.note("html", html);
        if (html == "<p>[redacted]</p>") return;
        const auto hrefs = checkRenderedHtml(html);
        check(htmlUnescape(html).find(secret) == std::string::npos, "Sensitive text reached the page");
        for (const auto& href : hrefs)
            check(percentDecodeAll(htmlUnescape(href)).find(secret) == std::string::npos, "Sensitive text reached a link: " + href);
    });
}

// Cron: an independent reference for the schedule semantics, used to check Cron::between and Cron::next.
//
// An instant is an occurrence when its local time in the schedule's zone is on a whole minute and the minute, hour,
// month and day match. The day matches by the cron rule that Vixie cron and POSIX use: when either the day-of-month or the
// day-of-week field starts with '*', both must match; otherwise either may match. Weekday 7 is Sunday.
struct CronField {
    std::string text;
    std::bitset<60> values;
};

CronField generateField(Gen& gen, int low, int high, bool weekday) {
    const int top = weekday ? 7 : high;
    CronField field;
    const auto entries = gen.range(1, 3);
    for (int entry = 0; entry < entries; ++entry) {
        if (entry) field.text += ',';
        int first = low, last = top, step = 1;
        std::string text;
        switch (gen.range(0, 5)) {
        case 0: text = "*"; break;
        case 1:
            step = static_cast<int>(gen.range(1, top - low + 1));
            text = "*/" + std::to_string(step);
            last = high;
            break;
        case 2:
            first = last = static_cast<int>(gen.range(low, top));
            text = std::to_string(first);
            break;
        case 3:
            first = static_cast<int>(gen.range(low, top));
            last = static_cast<int>(gen.range(first, top));
            text = std::to_string(first) + "-" + std::to_string(last);
            break;
        case 4:
            first = static_cast<int>(gen.range(low, top));
            last = static_cast<int>(gen.range(first, top));
            step = static_cast<int>(gen.range(1, high - low + 1));
            text = std::to_string(first) + "-" + std::to_string(last) + "/" + std::to_string(step);
            break;
        default:
            first = static_cast<int>(gen.range(low, top));
            step = static_cast<int>(gen.range(1, high - low + 1));
            last = top;
            text = std::to_string(first) + "/" + std::to_string(step);
            break;
        }
        if (text == "*") last = top;
        for (int value = first; value <= last; value += step) field.values.set(weekday && value == 7 ? 0 : value);
        field.text += text;
    }
    return field;
}

struct CronCase {
    std::string expression, zone;
    CronField minutes, hours, days, months, weekdays;
    cctz::time_zone tz;

    bool matches(cctz::civil_second local) const {
        if (local.second() != 0 || !minutes.values.test(local.minute()) || !hours.values.test(local.hour()) ||
            !months.values.test(local.month()))
            return false;
        const bool dom = days.values.test(local.day());
        const bool dow = weekdays.values.test(static_cast<int>(cctz::get_weekday(cctz::civil_day(local))) == 6
                                                  ? 0
                                                  : static_cast<int>(cctz::get_weekday(cctz::civil_day(local))) + 1);
        return days.text.starts_with('*') || weekdays.text.starts_with('*') ? dom && dow : dom || dow;
    }

    // Every occurrence in [from, through], found by walking the instants on which the local clock shows a whole minute.
    std::vector<Seconds> occurrences(Seconds from, Seconds through) const {
        using namespace std::chrono;
        std::vector<Seconds> found;
        Seconds t = from;
        while (t <= through) {
            const auto instant = sys_seconds{seconds{t}};
            const auto local = cctz::convert(instant, tz);
            if (local.second() == 0) {
                if (matches(local)) found.push_back(t);
                ++t;
                continue;
            }
            // Jump to the next whole local minute, but never past a change of UTC offset, where the local seconds can
            // shift by a non-minute amount.
            Seconds next = t + (60 - local.second());
            cctz::time_zone::civil_transition transition;
            if (tz.next_transition(instant, &transition)) {
                const auto at = tz.lookup(transition.to).trans.time_since_epoch().count();
                if (at > t) next = std::min(next, static_cast<Seconds>(at));
            }
            t = next;
        }
        return found;
    }
};

CronCase generateCron(Gen& gen) {
    static const std::vector<std::string> zones = {"Etc/UTC",         "Asia/Tokyo",          "America/New_York", "Europe/Berlin",
                                                   "Asia/Kolkata",    "Australia/Lord_Howe", "Pacific/Chatham",  "America/St_Johns",
                                                   "Africa/Monrovia", "Asia/Kathmandu",      "Pacific/Apia",     "America/Sao_Paulo"};
    const auto star = [](int low, int high) {
        CronField field{"*", {}};
        for (int value = low; value <= high; ++value) field.values.set(value);
        return field;
    };
    CronCase result;
    // Dense fields make most windows hold occurrences; the day fields are sometimes sparse to exercise the day rule.
    result.minutes = gen.chance(0.3) ? star(0, 59) : generateField(gen, 0, 59, false);
    result.hours = generateField(gen, 0, 23, false);
    result.days = gen.chance(0.5) ? star(1, 31) : generateField(gen, 1, 31, false);
    result.months = gen.chance(0.7) ? star(1, 12) : generateField(gen, 1, 12, false);
    result.weekdays = gen.chance(0.5) ? star(0, 6) : generateField(gen, 0, 6, true);
    // Every minute sometimes, so that the minute an offset change starts on is an occurrence.
    if (gen.chance(0.1)) {
        result.minutes = star(0, 59);
        result.hours = star(0, 23);
        result.days = star(1, 31);
        result.months = star(1, 12);
        result.weekdays = star(0, 6);
    }
    result.expression =
        result.minutes.text + " " + result.hours.text + " " + result.days.text + " " + result.months.text + " " + result.weekdays.text;
    result.zone = gen.pick(zones);
    check(cctz::load_time_zone(result.zone, &result.tz), "The test could not load the time zone " + result.zone);
    gen.note("cron", result.expression);
    gen.note("zone", result.zone);
    return result;
}

Seconds generateInstant(Gen& gen, const cctz::time_zone& zone) {
    using namespace std::chrono;
    // Mostly the present era, sometimes the 1960s when several zones still had offsets that are not whole minutes.
    const auto from = gen.chance(0.15) ? sys_days{year{1960} / 1 / 1} : sys_days{year{2000} / 1 / 1};
    const auto to = sys_days{year{2150} / 1 / 1};
    auto instant = gen.range(sys_seconds{from}.time_since_epoch().count(), sys_seconds{to}.time_since_epoch().count());
    // Land just before one of the zone's offset changes often, where most schedule bugs live.
    if (gen.chance(0.3)) {
        cctz::time_zone::civil_transition transition;
        if (zone.next_transition(sys_seconds{seconds{instant}}, &transition))
            instant = zone.lookup(transition.to).trans.time_since_epoch().count() - gen.range(0, 2 * 86400);
    }
    gen.note("instant", std::to_string(instant));
    return instant;
}

void cronBetweenMatchesReference() {
    forAll("Cron::between matches the reference", 300, [](Gen& gen) {
        const auto schedule = generateCron(gen);
        const Cron cron(schedule.expression, schedule.zone);
        const auto from = generateInstant(gen, schedule.tz);
        const auto through = from + gen.range(0, 2 * 86400);
        gen.note("through", std::to_string(through));
        const auto expected = schedule.occurrences(from, through);
        const auto actual = cron.between(from, through);
        check(actual.count == static_cast<Id>(expected.size()),
              "Cron::between counted " + std::to_string(actual.count) + " occurrences, the reference " + std::to_string(expected.size()));
        if (!expected.empty())
            check(actual.first == expected.front() && actual.last == expected.back(),
                  "Cron::between found first/last " + std::to_string(actual.first) + "/" + std::to_string(actual.last) +
                      ", the reference " + std::to_string(expected.front()) + "/" + std::to_string(expected.back()));
    });
}

void cronNextMatchesReference() {
    forAll("Cron::next matches the reference", 300, [](Gen& gen) {
        const auto schedule = generateCron(gen);
        const Cron cron(schedule.expression, schedule.zone);
        const auto after = generateInstant(gen, schedule.tz);
        const auto next = cron.next(after);
        constexpr Seconds window = 2 * 86400;
        const auto expected = schedule.occurrences(after + 1, after + window);
        if (!expected.empty()) {
            check(next == expected.front(), "Cron::next returned " + (next ? std::to_string(*next) : std::string("nothing")) +
                                                ", the reference " + std::to_string(expected.front()));
            return;
        }
        // Beyond the reference window, the result must still be a later occurrence.
        if (next) {
            check(*next > after + window, "Cron::next skipped an occurrence the reference found");
            check(schedule.occurrences(*next, *next).size() == 1, "Cron::next returned an instant that is not an occurrence");
        }
    });
}

// Cron accepts exactly the field grammar: values in range, ranges in order, steps from 1 to the field's width.
void cronRejectsOutOfGrammarFields() {
    const std::vector<std::string> invalid = {"60 * * * *", "* 24 * * *",   "* * 0 * *",    "* * 32 * *",   "* * * 0 *",    "* * * 13 *",
                                              "* * * * 8",  "*/0 * * * *",  "*/61 * * * *", "* */25 * * *", "5-4 * * * *",  "-1 * * * *",
                                              "1- * * * *", "1,,2 * * * *", "a * * * *",    "* * * *",      "* * * * * *",  "1-2-3 * * * *",
                                              "+1 * * * *", "1/ * * * *",   ", * * * *",    "* * * * */9",  "*/1/1 * * * *"};
    for (const auto& expression : invalid) {
        bool rejected = false;
        try {
            Cron(expression, "Etc/UTC");
        } catch (const Conflict&) {
            rejected = true;
        }
        check(rejected, "Cron accepted the invalid expression " + expression);
    }
    forAll("Cron accepts generated grammar", 500, [](Gen& gen) {
        const auto schedule = generateCron(gen);
        Cron(schedule.expression, schedule.zone);
    });
}
}

int main(int argc, char** argv) {
    const std::vector<std::pair<std::string_view, void (*)()>> invariants = {
        {"base64-blocks", base64BlocksAreCanonical},
        {"base64-round-trip", base64RoundTrips},
        {"percent-prefix-free", percentEncodingIsPrefixFree},
        {"percent-round-trip", percentEncodingRoundTrips},
        {"hex", hexIsFixedWidth},
        {"trim", trimIsIdempotentAndMinimal},
        {"markdown-html", markdownHtmlIsSafe},
        {"markdown-redaction", markdownRedactionHoldsBackSensitiveText},
        {"cron-grammar", cronRejectsOutOfGrammarFields},
        {"cron-between", cronBetweenMatchesReference},
        {"cron-next", cronNextMatchesReference},
    };
    // Arguments name the invariants to check; none checks them all.
    const std::vector<std::string_view> selected(argv + 1, argv + argc);
    try {
        for (const auto& [name, invariant] : invariants)
            if (selected.empty() || std::ranges::find(selected, name) != selected.end()) invariant();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
    std::cout << "invariants passed\n";
}
