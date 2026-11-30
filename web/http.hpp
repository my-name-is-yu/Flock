#pragma once
#include "flock/json.hpp"
#include "flock/person.hpp"
#include "flock/types.hpp"
#include <nlohmann/json.hpp>
#include <httplib.h>

#include <cstddef>
#include <string>
#include <string_view>

namespace flockv0 {
class Store;
struct WebCallbacks;
}

namespace flockv0::web {
inline constexpr std::size_t maxStandardPayload = 128 * 1024;
inline constexpr std::size_t maxUploadPayload = 7 * 1024 * 1024 + maxStandardPayload;

void reply(httplib::Response&, int status, const Json& body);
void error(httplib::Response&, int status, std::string_view code);
void error(httplib::Response&, int status, std::string_view code, std::string_view message);

Person person(const WebCallbacks&, const httplib::Request&);
bool hasWebIdentities(const WebCallbacks&);
// A listener that has web identities but cannot resolve them cannot take a new message.
bool canReceiveMessages(const WebCallbacks&);
// Post the person's message to the Bot conversation, or return the receipt of the same message sent earlier.
Json personMessage(Store&, const WebCallbacks&, const Person&, const std::string& bot, const std::string& text,
                   const std::string& clientMessageId, Id replyTo, const Json& attachments = Json::array());
std::string answerMessageId(Id task, Id wait, std::string_view text);
std::string_view conversationMediaKind(std::string_view mime);
}
