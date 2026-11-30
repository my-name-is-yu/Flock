#include "flock/secrets.hpp"
#include "task_interaction_storage.hpp"
#include "record_decode.hpp"
#include "flock/types.hpp"
#include "flock/json.hpp"
#include "flock/task_interaction.hpp"

#include <span>
#include <string>
#include <string_view>

#include <nlohmann/json.hpp>

namespace flockv0 {
namespace {
QuestionOption decodeQuestionOption(const Json& data, const RecordDecoder& row) {
    return {row.get<std::string>(data, "label"), row.get<std::string>(data, "value"), row.get<std::string>(data, "description")};
}

QuestionField decodeQuestionField(const Json& data, const RecordDecoder& row) {
    QuestionField field{.id = row.get<std::string>(data, "id"),
                        .prompt = row.get<std::string>(data, "question"),
                        .header = row.get<std::string>(data, "header"),
                        .required = row.get<bool>(data, "required"),
                        .multiple = row.get<bool>(data, "multiple"),
                        .freeform = row.get<bool>(data, "freeform"),
                        .initialAnswer = row.optional<std::string>(data, "initialAnswer")};
    for (const auto& option : row.array(row.require(data, "options"), "options"))
        field.options.push_back(row.nested("options." + std::to_string(field.options.size())).decodeClosed(option, decodeQuestionOption));
    return field;
}

Json questionPayload(std::string_view requestId, std::span<const QuestionField> fields) {
    auto projected = Json::array();
    for (const auto& field : fields) {
        auto options = Json::array();
        for (const auto& option : field.options)
            options.push_back({{"label", option.label}, {"value", option.value}, {"description", option.description}});
        Json data{{"id", field.id},
                  {"question", field.prompt},
                  {"header", field.header},
                  {"required", field.required},
                  {"multiple", field.multiple},
                  {"freeform", field.freeform},
                  {"options", std::move(options)}};
        if (field.initialAnswer) data["initialAnswer"] = *field.initialAnswer;
        projected.push_back(std::move(data));
    }
    return {{"requestId", requestId}, {"fields", std::move(projected)}};
}

}

Question decodeQuestion(const Json& data, const RecordDecoder& row) {
    Question question{row.get<std::string>(data, "requestId")};
    for (const auto& field : row.array(row.require(data, "fields"), "fields"))
        question.fields.push_back(row.nested("fields." + std::to_string(question.fields.size())).decodeClosed(field, decodeQuestionField));
    return question;
}

Json questionJson(const Question& question) {
    return questionPayload(question.requestId, question.fields);
}

void redactQuestion(Question& question, const SecretRedactor& scrub) {
    scrub.requirePublic(question.requestId);
    for (auto& field : question.fields) {
        for (auto* value : {&field.id, &field.prompt, &field.header}) *value = scrub.text(*value);
        if (field.initialAnswer) *field.initialAnswer = scrub.text(*field.initialAnswer);
        for (auto& option : field.options)
            for (auto* value : {&option.label, &option.value, &option.description}) *value = scrub.text(*value);
    }
}

}
