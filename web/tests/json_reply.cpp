// Regression property for d254bf0: four route files had their own JSON reply and threw on text that is not valid
// UTF-8, and the route files disagreed on the Content-Type. For any JSON value holding arbitrary bytes, web::reply must
// not throw, must send valid JSON with one Content-Type, and must keep every valid UTF-8 string unchanged.
#include "../http.hpp"
#include "../../tests/property.hpp"

#include <nlohmann/json.hpp>

#include <exception>
#include <iostream>
#include <string>

using namespace flockv0;
using flockv0::test::check;
using flockv0::test::forAll;
using flockv0::test::Gen;

namespace {
std::string text(Gen& gen, bool validUtf8) {
    static const std::vector<std::string> valid = {"a", " ", "\"", "\\", "\n", "\x7f", "é", "日本", "😀", std::string("\0", 1)};
    return gen.join(6, [&](Gen& g) { return validUtf8 || g.chance(0.6) ? g.pick(valid) : g.bytes(2); });
}

Json value(Gen& gen, int depth, bool validUtf8) {
    switch (depth > 0 ? gen.range(0, 3) : gen.range(0, 1)) {
    case 0: return text(gen, validUtf8);
    case 1: return gen.range(-5, 5);
    case 2: {
        auto array = Json::array();
        for (auto count = gen.range(0, 3); count > 0; --count) array.push_back(value(gen, depth - 1, validUtf8));
        return array;
    }
    default: {
        auto object = Json::object();
        for (auto count = gen.range(0, 3); count > 0; --count) object[text(gen, validUtf8)] = value(gen, depth - 1, validUtf8);
        return object;
    }
    }
}

void replySendsValidJson() {
    forAll("web::reply sends valid JSON for any bytes", 2000, [](Gen& gen) {
        const bool validUtf8 = gen.chance(0.3);
        const auto body = value(gen, 3, validUtf8);
        gen.note("body", body.dump(-1, ' ', true, Json::error_handler_t::replace));
        httplib::Response response;
        web::reply(response, 200, body);
        check(response.status == 200, "web::reply changed the status");
        check(response.get_header_value("Content-Type") == "application/json; charset=utf-8", "web::reply sent another Content-Type");
        const auto parsed = Json::parse(response.body, nullptr, false);
        check(!parsed.is_discarded(), "web::reply sent text that is not valid JSON and UTF-8");
        if (validUtf8) check(parsed == body, "web::reply changed valid UTF-8 text");
    });
}
}

int main() {
    try {
        replySendsValidJson();
    } catch (const std::exception& error) {
        std::cerr << error.what() << '\n';
        return 1;
    }
}
