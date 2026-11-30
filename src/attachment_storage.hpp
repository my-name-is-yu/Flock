#pragma once

#include "flock/json.hpp"
#include "flock/task_attachment.hpp"
#include "flock/types.hpp"

#include <string_view>
#include <vector>

namespace flockv0 {
class Database;
class SecretRedactor;
class Statement;
struct ModelImage;
namespace conversation { struct Message; }

class AttachmentStorage {
public:
    explicit AttachmentStorage(Database& db) : db_(db) {}
    void saveAttachments(Id, const Json&);
    Json inspectAttachment(std::string_view bot, Id throughMessage, const Json&);
    Json attachmentViews(Id) const;
    std::vector<ModelImage> inspectedImages(std::string_view bot, Id message, const Json& steps) const;
    bool hasAttachment(std::string_view bot, Id throughMessage, const Json& args) const;
    std::vector<TaskAttachmentRef> selectForTask(const conversation::Message&, const Json& args) const;
    // A file the person attached to one of their own messages in this conversation.
    AttachmentFile personAttachment(const conversation::Message&, const Json& args, const SecretRedactor&) const;
    std::vector<AttachmentFile> taskAttachments(std::string_view bot, const std::vector<TaskAttachmentRef>&,
                                                const SecretRedactor&) const;
private:
    Statement scopedAttachment(std::string_view bot, Id throughMessage, const Json& args) const;
    Database& db_;
};
}
