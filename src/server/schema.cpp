#include "server/schema.h"

#include <yyjson.h>

#include <algorithm>
#include <memory>
#include <string>
#include <unordered_set>
#include <vector>

namespace dockbase::server {
namespace {

using JsonDocument = std::unique_ptr<yyjson_doc, decltype(&yyjson_doc_free)>;

struct Field {
    std::string name;
    std::string type;
    bool required;
};

JsonDocument parse(std::string_view json) {
    return {yyjson_read(json.data(), json.size(), YYJSON_READ_NOFLAG), yyjson_doc_free};
}

bool valid_name(std::string_view name) {
    if (name.empty() || name.size() > 64 ||
        !((name.front() >= 'a' && name.front() <= 'z') || name.front() == '_'))
        return false;
    if (name == "id" || name == "collection" || name == "owner_id")
        return false;
    return std::all_of(name.begin(), name.end(), [](char ch) {
        return (ch >= 'a' && ch <= 'z') || (ch >= '0' && ch <= '9') || ch == '_';
    });
}

std::optional<std::string> parse_fields(std::string_view json, std::vector<Field> &fields) {
    if (json.size() > 16 * 1024)
        return "Field definitions exceed 16384 bytes";
    auto document = parse(json);
    auto *root = document ? yyjson_doc_get_root(document.get()) : nullptr;
    if (!yyjson_is_arr(root) || yyjson_arr_size(root) > 64)
        return "Fields must be an array of at most 64 definitions";
    std::unordered_set<std::string> names;
    yyjson_arr_iter iterator;
    yyjson_arr_iter_init(root, &iterator);
    while (auto *item = yyjson_arr_iter_next(&iterator)) {
        if (!yyjson_is_obj(item) || yyjson_obj_size(item) != 3)
            return "Each field must contain name, type, and required";
        auto *name_value = yyjson_obj_get(item, "name");
        auto *type_value = yyjson_obj_get(item, "type");
        auto *required_value = yyjson_obj_get(item, "required");
        if (!yyjson_is_str(name_value) || !yyjson_is_str(type_value) ||
            !yyjson_is_bool(required_value))
            return "Field name and type must be strings; required must be boolean";
        const std::string_view name(yyjson_get_str(name_value), yyjson_get_len(name_value));
        const std::string_view type(yyjson_get_str(type_value), yyjson_get_len(type_value));
        if (!valid_name(name) || !names.emplace(name).second)
            return "Field names must be unique lowercase identifiers";
        if (type != "text" && type != "integer" && type != "number" &&
            type != "boolean" && type != "json")
            return "Field type must be text, integer, number, boolean, or json";
        fields.push_back({std::string(name), std::string(type), yyjson_get_bool(required_value)});
    }
    return std::nullopt;
}

bool matches_type(const yyjson_val *value, std::string_view type) {
    if (type == "text")
        return yyjson_is_str(value);
    if (type == "integer")
        return yyjson_is_int(value);
    if (type == "number")
        return yyjson_is_num(value);
    if (type == "boolean")
        return yyjson_is_bool(value);
    return true;
}

} // namespace

std::optional<std::string> validate_field_definitions(std::string_view fields_json) {
    std::vector<Field> fields;
    return parse_fields(fields_json, fields);
}

std::optional<std::string> validate_record_fields(std::string_view fields_json,
                                                  std::string_view document_json) {
    std::vector<Field> fields;
    if (auto failure = parse_fields(fields_json, fields))
        return "Stored collection schema is invalid: " + *failure;
    auto document = parse(document_json);
    auto *root = document ? yyjson_doc_get_root(document.get()) : nullptr;
    if (!yyjson_is_obj(root))
        return "Record data must be a JSON object";
    std::unordered_set<std::string_view> seen;
    yyjson_obj_iter iterator;
    yyjson_obj_iter_init(root, &iterator);
    while (auto *key = yyjson_obj_iter_next(&iterator)) {
        const std::string_view name(yyjson_get_str(key), yyjson_get_len(key));
        if (!seen.insert(name).second)
            return "Record data contains duplicate field names";
        const auto found = std::find_if(fields.begin(), fields.end(),
                                        [name](const Field &field) { return field.name == name; });
        if (found == fields.end())
            return "Record contains an undefined field: " + std::string(name);
        auto *value = yyjson_obj_iter_get_val(key);
        if (yyjson_is_null(value)) {
            if (found->required)
                return "Required field cannot be null: " + found->name;
            continue;
        }
        if (!matches_type(value, found->type))
            return "Field has the wrong type: " + found->name;
    }
    for (const auto &field : fields) {
        if (field.required && !seen.contains(field.name))
            return "Required field is missing: " + field.name;
    }
    return std::nullopt;
}

std::optional<std::string> validate_record_filter(std::string_view fields_json,
                                                  std::string_view field,
                                                  std::string_view value_json) {
    if (!valid_name(field) || value_json.empty() || value_json.size() > 256)
        return "Filter field or value is invalid";
    std::vector<Field> fields;
    if (auto failure = parse_fields(fields_json, fields))
        return "Stored collection schema is invalid: " + *failure;
    const auto found = std::find_if(fields.begin(), fields.end(),
                                    [field](const Field &item) { return item.name == field; });
    if (found == fields.end() || found->type == "json")
        return "Filter field must be a declared scalar field";
    auto document = parse(value_json);
    auto *value = document ? yyjson_doc_get_root(document.get()) : nullptr;
    if (!value || (!yyjson_is_null(value) && !matches_type(value, found->type)))
        return "Filter value does not match the field type";
    return std::nullopt;
}

} // namespace dockbase::server
