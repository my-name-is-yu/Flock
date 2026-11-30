#include "http.hpp"
#include "flock/bot_profile.hpp"
#include "flock/conversation_intake.hpp"
#include "flock/digest.hpp"
#include "flock/intake.hpp"
#include "flock/limits.hpp"
#include "flock/web.hpp"
#include "flock/web_conversation_intake.hpp"

#include <algorithm>
#include <array>
#include <nlohmann/json.hpp>

namespace flockv0::web {
std::string_view conversationMediaKind(std::string_view mime) {
    if (limits::messages::isAttachmentImage(mime)) return "image";
    constexpr std::array<std::string_view, 17> media{
        "audio/aac", "audio/flac", "audio/mp4", "audio/mpeg", "audio/ogg", "audio/wav", "audio/webm", "audio/x-flac",
        "audio/x-m4a", "audio/x-wav", "video/mp4", "video/mpeg", "video/ogg", "video/quicktime", "video/webm",
        "video/x-m4v", "video/x-quicktime"
    };
    if (std::ranges::find(media, mime) != media.end()) return mime.substr(0, mime.find('/'));
    return {};
}

void reply(httplib::Response& res, int status, const Json& body) {
    res.status = status;
    res.set_content(body.dump(-1, ' ', false, Json::error_handler_t::replace), "application/json; charset=utf-8");
}

void error(httplib::Response& res, int status, std::string_view code) {
    reply(res, status, {{"error", code}});
}

void error(httplib::Response& res, int status, std::string_view code, std::string_view message) {
    reply(res, status, {{"error", code}, {"message", message}});
}

Json personMessage(Store& store, const WebCallbacks& callbacks, const Person& actor, const std::string& bot, const std::string& text,
                   const std::string& clientMessageId, Id replyTo, const Json& attachments) {
    if (const auto previous = WebConversationIntake(store).receipt(actor, bot, clientMessageId, text, replyTo, attachments))
        return *previous;
    Intake intake;
    try {
        intake = callbacks.intake(bot, text);
    } catch (const BotProfileError& e) {
        if (e.code == "removed_bot_setting") throw;
    } catch (const std::exception&) {
    }
    // The caller supplies only a Bot and text. Routing and config come from the callback.
    intake.botId = bot;
    intake.request = text;
    return hasWebIdentities(callbacks) ? WebConversationIntake(store).receiveWeb(actor, intake, clientMessageId, text, replyTo, attachments)
                                       : ConversationIntake(store).receive(actor, intake, clientMessageId, text, replyTo, attachments);
}

bool canReceiveMessages(const WebCallbacks& callbacks) {
    return !hasWebIdentities(callbacks) || static_cast<bool>(callbacks.resolveIdentity);
}

std::string answerMessageId(Id task, Id wait, std::string_view text) {
    // A retry of the same answer is the same message, and a new answer to a question still open is a new one.
    return "card-answer:" + std::to_string(task) + ":" + std::to_string(wait) + ":" + sha256Hex(text).substr(0, 16);
}
}
