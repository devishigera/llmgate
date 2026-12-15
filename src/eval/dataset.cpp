#include "llmgate/eval/dataset.h"

#include <nlohmann/json.hpp>

#include <fstream>
#include <initializer_list>
#include <iterator>
#include <set>

namespace llmgate::eval {

namespace {

using json = nlohmann::json;

[[noreturn]] void fail(const std::string& message) { throw DatasetError("dataset: " + message); }

std::string join(const std::string& base, const std::string& key) {
    return base.empty() ? key : base + "." + key;
}

void reject_unknown(const json& obj, std::initializer_list<const char*> allowed,
                    const std::string& path) {
    for (auto it = obj.begin(); it != obj.end(); ++it) {
        bool known = false;
        for (const char* name : allowed) {
            if (it.key() == name) known = true;
        }
        if (!known) fail("unknown field \"" + join(path, it.key()) + "\" (check the spelling)");
    }
}

const json* find(const json& obj, const std::string& key) {
    auto it = obj.find(key);
    return it == obj.end() ? nullptr : &*it;
}

const json* require(const json& obj, const std::string& key, const std::string& base) {
    const json* v = find(obj, key);
    if (v == nullptr) fail("missing required field \"" + join(base, key) + "\"");
    return v;
}

void expect_object(const json& v, const std::string& path) {
    if (!v.is_object()) fail(path + " must be an object");
}

std::string non_empty_string(const json& v, const std::string& path) {
    if (!v.is_string()) fail(path + " must be a string");
    std::string s = v.get<std::string>();
    if (s.empty()) fail(path + " must not be empty");
    return s;
}

CheckType type_from_name(const std::string& name, const std::string& path) {
    static const CheckType all[] = {CheckType::Contains,    CheckType::ContainsAny, CheckType::NotContains,
                                    CheckType::Equals,      CheckType::StartsWith,  CheckType::MinChars,
                                    CheckType::MaxChars,    CheckType::IsJson};
    std::string names;
    for (CheckType t : all) {
        if (name == to_string(t)) return t;
        names += (names.empty() ? "" : ", ") + std::string(to_string(t));
    }
    fail(path + " must be one of: " + names + " (got \"" + name + "\")");
}

Check parse_check(const json& v, const std::string& base) {
    expect_object(v, base);
    Check c;
    c.type = type_from_name(non_empty_string(*require(v, "type", base), join(base, "type")),
                            join(base, "type"));
    switch (c.type) {
        case CheckType::Contains:
        case CheckType::NotContains:
        case CheckType::Equals:
        case CheckType::StartsWith:
            reject_unknown(v, {"type", "value", "ignore_case"}, base);
            c.text = non_empty_string(*require(v, "value", base), join(base, "value"));
            break;
        case CheckType::ContainsAny: {
            reject_unknown(v, {"type", "values", "ignore_case"}, base);
            const json& arr = *require(v, "values", base);
            if (!arr.is_array() || arr.empty()) fail(join(base, "values") + " must be a non-empty array");
            for (std::size_t i = 0; i < arr.size(); ++i) {
                c.any.push_back(non_empty_string(arr[i], join(base, "values[" + std::to_string(i) + "]")));
            }
            break;
        }
        case CheckType::MinChars:
        case CheckType::MaxChars: {
            reject_unknown(v, {"type", "value"}, base);
            const json& n = *require(v, "value", base);
            if (!n.is_number_integer() || n.get<long long>() < 0 || n.get<long long>() > 10000000) {
                fail(join(base, "value") + " must be a whole number from 0 to 10000000");
            }
            c.number = n.get<long long>();
            break;
        }
        case CheckType::IsJson:
            reject_unknown(v, {"type"}, base);
            break;
    }
    if (const json* ic = find(v, "ignore_case")) {
        if (!ic->is_boolean()) fail(join(base, "ignore_case") + " must be true or false");
        c.ignore_case = ic->get<bool>();
    }
    return c;
}

TestCase parse_case(const json& v, const std::string& base) {
    expect_object(v, base);
    reject_unknown(v, {"id", "prompt", "system", "max_tokens", "tags", "checks"}, base);

    TestCase tc;
    tc.id = non_empty_string(*require(v, "id", base), join(base, "id"));
    tc.prompt = non_empty_string(*require(v, "prompt", base), join(base, "prompt"));
    if (const json* x = find(v, "system")) tc.system = non_empty_string(*x, join(base, "system"));
    if (const json* x = find(v, "max_tokens")) {
        if (!x->is_number_integer() || x->get<long long>() < 1 || x->get<long long>() > 8192) {
            fail(join(base, "max_tokens") + " must be a whole number from 1 to 8192");
        }
        tc.max_tokens = static_cast<int>(x->get<long long>());
    }
    if (const json* x = find(v, "tags")) {
        if (!x->is_array()) fail(join(base, "tags") + " must be an array");
        for (std::size_t i = 0; i < x->size(); ++i) {
            tc.tags.push_back(non_empty_string((*x)[i], join(base, "tags[" + std::to_string(i) + "]")));
        }
    }
    const json& checks = *require(v, "checks", base);
    if (!checks.is_array() || checks.empty()) {
        fail(join(base, "checks") + " must be a non-empty array (a case with no check would always pass)");
    }
    for (std::size_t i = 0; i < checks.size(); ++i) {
        tc.checks.push_back(parse_check(checks[i], join(base, "checks[" + std::to_string(i) + "]")));
    }
    return tc;
}

}  // namespace

const char* to_string(CheckType type) {
    switch (type) {
        case CheckType::Contains: return "contains";
        case CheckType::ContainsAny: return "contains_any";
        case CheckType::NotContains: return "not_contains";
        case CheckType::Equals: return "equals";
        case CheckType::StartsWith: return "starts_with";
        case CheckType::MinChars: return "min_chars";
        case CheckType::MaxChars: return "max_chars";
        case CheckType::IsJson: return "is_json";
    }
    return "?";
}

Dataset load_dataset_from_string(const std::string& json_text) {
    json root;
    try {
        root = json::parse(json_text);
    } catch (const json::parse_error& e) {
        throw DatasetError(std::string("dataset: invalid JSON: ") + e.what());
    }
    if (!root.is_object()) fail("the top level must be a JSON object { ... }");
    reject_unknown(root, {"name", "cases"}, "");

    Dataset ds;
    if (const json* x = find(root, "name")) ds.name = non_empty_string(*x, "name");

    const json& cases = *require(root, "cases", "");
    if (!cases.is_array() || cases.empty()) fail("cases must be a non-empty array");

    std::set<std::string> ids;
    for (std::size_t i = 0; i < cases.size(); ++i) {
        TestCase tc = parse_case(cases[i], "cases[" + std::to_string(i) + "]");
        if (!ids.insert(tc.id).second) fail("duplicate case id \"" + tc.id + "\"");
        ds.cases.push_back(std::move(tc));
    }
    return ds;
}

Dataset load_dataset_from_file(const std::string& path) {
    std::ifstream in(path);
    if (!in.is_open()) fail("cannot open file \"" + path + "\"");
    const std::string text((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
    return load_dataset_from_string(text);
}

}  // namespace llmgate::eval
