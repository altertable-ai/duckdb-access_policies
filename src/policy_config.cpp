#include "policy_config.hpp"

#include "duckdb/catalog/default/default_types.hpp"
#include "duckdb/common/json_document.hpp"
#include "duckdb/common/sql_identifier.hpp"
#include "duckdb/common/string_util.hpp"

namespace duckdb {

static constexpr const char *SETTING_NAME = "access_policies";

[[noreturn]] static void ThrowConfigError(const string &message) {
	throw InvalidInputException("Invalid value for \"%s\": %s", SETTING_NAME, message);
}

//===--------------------------------------------------------------------===//
// Names
//===--------------------------------------------------------------------===//
string TagSelector::ToString() const {
	if (!has_value) {
		return "tag " + name;
	}
	return "tag " + name + "=" + value;
}

QualifiedObjectName QualifiedObjectName::Parse(const string &text, idx_t expected_parts, const string &policy_name) {
	QualifiedObjectName result;
	string current;
	bool quoted = false;
	bool part_was_quoted = false;
	for (idx_t i = 0; i < text.size(); i++) {
		auto c = text[i];
		if (quoted) {
			if (c == '"') {
				if (i + 1 < text.size() && text[i + 1] == '"') {
					current += '"';
					i++;
				} else {
					quoted = false;
				}
			} else {
				current += c;
			}
		} else if (c == '"') {
			if (!current.empty()) {
				ThrowConfigError(StringUtil::Format("policy \"%s\": invalid name \"%s\"", policy_name, text));
			}
			quoted = true;
			part_was_quoted = true;
		} else if (c == '.') {
			if (current.empty() && !part_was_quoted) {
				ThrowConfigError(StringUtil::Format("policy \"%s\": invalid name \"%s\"", policy_name, text));
			}
			result.parts.push_back(current);
			current.clear();
			part_was_quoted = false;
		} else {
			current += c;
		}
	}
	if (quoted || (current.empty() && !part_was_quoted)) {
		ThrowConfigError(StringUtil::Format("policy \"%s\": invalid name \"%s\"", policy_name, text));
	}
	result.parts.push_back(current);
	if (result.parts.size() != expected_parts) {
		ThrowConfigError(
		    StringUtil::Format("policy \"%s\": \"%s\" must have the form %s", policy_name, text,
		                       expected_parts == 4 ? "catalog.schema.table.column" : "catalog.schema.table"));
	}
	return result;
}

bool QualifiedObjectName::MatchesTable(const string &catalog, const string &schema, const string &table) const {
	return parts.size() >= 3 && StringUtil::CIEquals(parts[0], catalog) && StringUtil::CIEquals(parts[1], schema) &&
	       StringUtil::CIEquals(parts[2], table);
}

bool QualifiedObjectName::MatchesColumn(const string &catalog, const string &schema, const string &table,
                                        const string &column) const {
	return parts.size() == 4 && MatchesTable(catalog, schema, table) && StringUtil::CIEquals(parts[3], column);
}

string QualifiedObjectName::ToString() const {
	vector<string> quoted;
	for (auto &part : parts) {
		quoted.push_back(SQLIdentifier::ToString(part));
	}
	return StringUtil::Join(quoted, ".");
}

//===--------------------------------------------------------------------===//
// Type keys
//===--------------------------------------------------------------------===//
static constexpr const char *JSON_TYPE_KEY = "JSON";

//! The type id a `by_type` key names. JSON is a VARCHAR with an alias, so it has a key of its own
static string CanonicalTypeKey(const string &key, const string &policy_name) {
	auto upper = StringUtil::Upper(StringUtil::Replace(key, "\t", " "));
	if (upper == JSON_TYPE_KEY) {
		return JSON_TYPE_KEY;
	}
	for (idx_t i = 0; i < 256; i++) {
		auto id = static_cast<LogicalTypeId>(i);
		string name, enum_name;
		try {
			name = LogicalTypeIdToString(id);
			enum_name = EnumUtil::ToString(id);
		} catch (std::exception &) {
			// not a type id
			continue;
		}
		if (StringUtil::CIEquals(name, upper) || StringUtil::CIEquals(enum_name, upper)) {
			switch (id) {
			case LogicalTypeId::INVALID:
			case LogicalTypeId::SQLNULL:
			case LogicalTypeId::UNKNOWN:
			case LogicalTypeId::ANY:
			case LogicalTypeId::UNBOUND:
				break;
			default:
				return LogicalTypeIdToString(id);
			}
		}
	}
	auto id = DefaultTypeGenerator::GetDefaultType(Identifier(key));
	switch (id) {
	case LogicalTypeId::INVALID:
	case LogicalTypeId::SQLNULL:
	case LogicalTypeId::UNKNOWN:
	case LogicalTypeId::ANY:
	case LogicalTypeId::UNBOUND:
		ThrowConfigError(StringUtil::Format("mask \"%s\": unknown type \"%s\" in \"by_type\"", policy_name, key));
	default:
		return LogicalTypeIdToString(id);
	}
}

const string &Policy::MaskFor(const LogicalType &type) const {
	auto find = [&](const string &key) -> optional_ptr<const string> {
		for (auto &entry : by_type) {
			if (entry.first == key) {
				return &entry.second;
			}
		}
		return nullptr;
	};
	if (type.IsJSONType()) {
		auto json = find(JSON_TYPE_KEY);
		if (json) {
			return *json;
		}
	}
	auto entry = find(LogicalTypeIdToString(type.id()));
	if (entry) {
		return *entry;
	}
	return default_expression;
}

string Policy::SelectorToString() const {
	if (has_tag) {
		return tag.ToString();
	}
	vector<string> names;
	for (auto &object : objects) {
		names.push_back(object.ToString());
	}
	return StringUtil::Join(names, ", ");
}

bool AccessPolicies::UsesTags() const {
	for (auto &mask : masks) {
		if (mask.has_tag) {
			return true;
		}
	}
	for (auto &filter : row_filters) {
		if (filter.has_tag) {
			return true;
		}
	}
	return false;
}

//===--------------------------------------------------------------------===//
// Parsing
//===--------------------------------------------------------------------===//
static string JSONTypeName(const JSONValue &value) {
	switch (value.GetType()) {
	case JSONValueType::JSON_NULL:
		return "null";
	case JSONValueType::BOOLEAN:
		return "a boolean";
	case JSONValueType::UNSIGNED_INTEGER:
	case JSONValueType::SIGNED_INTEGER:
	case JSONValueType::DOUBLE:
	case JSONValueType::RAW:
		return "a number";
	case JSONValueType::STRING:
		return "a string";
	case JSONValueType::ARRAY:
		return "an array";
	case JSONValueType::OBJECT:
		return "an object";
	default:
		return "invalid";
	}
}

//! The members of an object, refusing unknown and duplicate keys
static unordered_map<string, JSONValue> ObjectMembers(const JSONValue &object, const string &what,
                                                      const unordered_set<string> &allowed) {
	if (!object.IsObject()) {
		ThrowConfigError(StringUtil::Format("%s must be an object, not %s", what, JSONTypeName(object)));
	}
	unordered_map<string, JSONValue> members;
	object.IterateObject([&](const string &key, JSONValue value) {
		if (allowed.find(key) == allowed.end()) {
			ThrowConfigError(StringUtil::Format("unknown field \"%s\" in %s", key, what));
		}
		if (!members.emplace(key, value).second) {
			ThrowConfigError(StringUtil::Format("duplicate field \"%s\" in %s", key, what));
		}
	});
	return members;
}

static string GetString(const JSONValue &value, const string &what) {
	if (!value.IsString()) {
		ThrowConfigError(StringUtil::Format("%s must be a string, not %s", what, JSONTypeName(value)));
	}
	return value.GetString();
}

static string GetNonEmptyString(const JSONValue &value, const string &what) {
	auto result = GetString(value, what);
	if (result.empty()) {
		ThrowConfigError(StringUtil::Format("%s cannot be empty", what));
	}
	return result;
}

static TagSelector ParseTag(const JSONValue &value, const string &policy_name) {
	auto what = StringUtil::Format("the tag selector of policy \"%s\"", policy_name);
	auto members = ObjectMembers(value, what, {"name", "value"});
	TagSelector tag;
	auto name = members.find("name");
	if (name == members.end()) {
		ThrowConfigError(StringUtil::Format("missing field \"name\" in %s", what));
	}
	tag.name = GetNonEmptyString(name->second, "the tag name of policy \"" + policy_name + "\"");
	auto tag_value = members.find("value");
	if (tag_value != members.end()) {
		tag.has_value = true;
		tag.value = GetString(tag_value->second, "the tag value of policy \"" + policy_name + "\"");
	}
	return tag;
}

static vector<QualifiedObjectName> ParseObjects(const JSONValue &value, const string &field, idx_t parts,
                                                const string &policy_name) {
	if (!value.IsArray()) {
		ThrowConfigError(StringUtil::Format("\"%s\" of policy \"%s\" must be an array of names, not %s", field,
		                                    policy_name, JSONTypeName(value)));
	}
	vector<QualifiedObjectName> result;
	value.IterateArray([&](JSONValue entry) {
		auto text = GetNonEmptyString(entry, "a name in \"" + field + "\" of policy \"" + policy_name + "\"");
		result.push_back(QualifiedObjectName::Parse(text, parts, policy_name));
	});
	if (result.empty()) {
		ThrowConfigError(
		    StringUtil::Format("\"%s\" of policy \"%s\" cannot be empty: give a selector", field, policy_name));
	}
	return result;
}

static Policy ParsePolicy(const JSONValue &value, PolicyKind kind, idx_t index) {
	auto is_mask = kind == PolicyKind::MASK;
	auto list = is_mask ? "masks" : "row_filters";
	auto objects_field = is_mask ? "columns" : "tables";
	auto what = StringUtil::Format("entry %llu of \"%s\"", index + 1, list);
	unordered_set<string> allowed {"name", "tag", objects_field};
	if (is_mask) {
		allowed.insert("by_type");
		allowed.insert("default");
	} else {
		allowed.insert("filter");
	}
	auto members = ObjectMembers(value, what, allowed);

	Policy policy;
	policy.kind = kind;
	auto name = members.find("name");
	if (name == members.end()) {
		ThrowConfigError(StringUtil::Format("missing field \"name\" in %s", what));
	}
	policy.name = GetNonEmptyString(name->second, "the name of " + what);

	auto tag = members.find("tag");
	auto objects = members.find(objects_field);
	if (tag == members.end() && objects == members.end()) {
		ThrowConfigError(StringUtil::Format("policy \"%s\" has no selector: give either \"tag\" or \"%s\"", policy.name,
		                                    objects_field));
	}
	if (tag != members.end() && objects != members.end()) {
		ThrowConfigError(
		    StringUtil::Format("policy \"%s\" has more than one selector: give either \"tag\" or \"%s\", not both",
		                       policy.name, objects_field));
	}
	if (tag != members.end()) {
		policy.has_tag = true;
		policy.tag = ParseTag(tag->second, policy.name);
	} else {
		policy.objects = ParseObjects(objects->second, objects_field, is_mask ? 4 : 3, policy.name);
	}

	if (is_mask) {
		auto by_type = members.find("by_type");
		if (by_type != members.end()) {
			auto types_what = StringUtil::Format("\"by_type\" of mask \"%s\"", policy.name);
			if (!by_type->second.IsObject()) {
				ThrowConfigError(
				    StringUtil::Format("%s must be an object, not %s", types_what, JSONTypeName(by_type->second)));
			}
			by_type->second.IterateObject([&](const string &key, JSONValue expression) {
				auto canonical = CanonicalTypeKey(key, policy.name);
				for (auto &existing : policy.by_type) {
					if (existing.first == canonical) {
						ThrowConfigError(
						    StringUtil::Format("%s has more than one key for type %s", types_what, canonical));
					}
				}
				auto sql = GetNonEmptyString(expression, "the expression for " + key + " in " + types_what);
				policy.by_type.emplace_back(canonical, std::move(sql));
			});
		}
		auto default_expression = members.find("default");
		if (default_expression != members.end()) {
			policy.default_expression =
			    GetNonEmptyString(default_expression->second, "\"default\" of mask \"" + policy.name + "\"");
		}
	} else {
		auto filter = members.find("filter");
		if (filter == members.end()) {
			ThrowConfigError(StringUtil::Format("missing field \"filter\" in row filter \"%s\"", policy.name));
		}
		policy.filter = GetNonEmptyString(filter->second, "\"filter\" of row filter \"" + policy.name + "\"");
	}
	return policy;
}

static vector<Policy> ParsePolicies(const JSONValue &value, PolicyKind kind) {
	auto list = kind == PolicyKind::MASK ? "masks" : "row_filters";
	if (!value.IsArray()) {
		ThrowConfigError(StringUtil::Format("\"%s\" must be an array, not %s", list, JSONTypeName(value)));
	}
	vector<Policy> result;
	value.IterateArray([&](JSONValue entry) { result.push_back(ParsePolicy(entry, kind, result.size())); });
	return result;
}

shared_ptr<const AccessPolicies> AccessPolicies::Parse(const string &json) {
	JSONParseError error;
	auto document = JSONDocument::TryParse(json.c_str(), json.size(), error);
	if (!document) {
		ThrowConfigError(StringUtil::Format("not valid JSON (%s at position %llu)", error.message,
		                                    static_cast<uint64_t>(error.position)));
	}
	auto members = ObjectMembers(document->GetRoot(), "the value", {"principal", "attributes", "masks", "row_filters"});

	auto result = make_shared_ptr<AccessPolicies>();
	auto principal = members.find("principal");
	if (principal != members.end() && !principal->second.IsNull()) {
		result->has_principal = true;
		result->principal = GetString(principal->second, "\"principal\"");
	}
	auto attributes = members.find("attributes");
	if (attributes != members.end()) {
		if (!attributes->second.IsObject()) {
			ThrowConfigError(
			    StringUtil::Format("\"attributes\" must be an object, not %s", JSONTypeName(attributes->second)));
		}
		attributes->second.IterateObject([&](const string &key, JSONValue value) {
			if (result->attributes.find(key) != result->attributes.end()) {
				ThrowConfigError(StringUtil::Format("duplicate attribute \"%s\"", key));
			}
			if (value.IsNull()) {
				// a NULL attribute is the same as a missing one
				return;
			}
			result->attributes[key] = GetString(value, "attribute \"" + key + "\"");
		});
	}
	auto masks = members.find("masks");
	if (masks != members.end()) {
		result->masks = ParsePolicies(masks->second, PolicyKind::MASK);
	}
	auto row_filters = members.find("row_filters");
	if (row_filters != members.end()) {
		result->row_filters = ParsePolicies(row_filters->second, PolicyKind::ROW_FILTER);
	}

	unordered_set<string> names;
	for (auto list : {&result->masks, &result->row_filters}) {
		for (auto &policy : *list) {
			if (!names.insert(policy.name).second) {
				ThrowConfigError(StringUtil::Format("duplicate policy name \"%s\"", policy.name));
			}
		}
	}
	return std::move(result);
}

} // namespace duckdb
