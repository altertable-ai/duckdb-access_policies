#include "policy_config.hpp"

#include "duckdb/common/json_document.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/common/sql_identifier.hpp"

namespace duckdb {

//===--------------------------------------------------------------------===//
// Names
//===--------------------------------------------------------------------===//
//! The form of a name with that many parts, for error messages
static const char *NameForm(idx_t parts) {
	switch (parts) {
	case 1:
		return "catalog";
	case 2:
		return "catalog.schema";
	case 3:
		return "catalog.schema.table";
	default:
		return "catalog.schema.table.column";
	}
}

QualifiedObjectName QualifiedObjectName::Parse(const string &text, idx_t expected_parts, const string &owner) {
	auto invalid = [&]() {
		PolicyError::InvalidSetting(StringUtil::Format("%s: invalid name \"%s\"", owner, text));
	};
	QualifiedObjectName result;
	string current;
	bool quoted = false;
	bool part_was_quoted = false;
	for (idx_t i = 0; i < text.size(); i++) {
		auto c = text[i];
		if (quoted) {
			if (c != '"') {
				current += c;
			} else if (i + 1 < text.size() && text[i + 1] == '"') {
				current += '"';
				i++;
			} else {
				quoted = false;
			}
		} else if (c == '"') {
			if (!current.empty()) {
				invalid();
			}
			quoted = true;
			part_was_quoted = true;
		} else if (c == '.') {
			if (current.empty() && !part_was_quoted) {
				invalid();
			}
			result.parts.push_back(current);
			current.clear();
			part_was_quoted = false;
		} else {
			current += c;
		}
	}
	if (quoted || (current.empty() && !part_was_quoted)) {
		invalid();
	}
	result.parts.push_back(current);
	if (result.parts.size() != expected_parts) {
		PolicyError::InvalidSetting(
		    StringUtil::Format("%s: \"%s\" must have the form %s", owner, text, NameForm(expected_parts)));
	}
	return result;
}

string QualifiedObjectName::Key(const vector<string> &parts) {
	string key;
	for (auto &part : parts) {
		// a separator that no identifier contains
		key += StringUtil::Lower(part);
		key += '\0';
	}
	return key;
}

//===--------------------------------------------------------------------===//
// Tables and tags
//===--------------------------------------------------------------------===//
bool TableSet::Matches(const vector<string> &table) const {
	D_ASSERT(table.size() == 3 && parts.size() <= 3);
	for (idx_t i = 0; i < parts.size(); i++) {
		if (!StringUtil::CIEquals(parts[i], table[i])) {
			return false;
		}
	}
	return true;
}

static string QualifiedName(const vector<string> &parts) {
	vector<string> quoted;
	for (auto &part : parts) {
		quoted.push_back(SQLIdentifier::ToString(part));
	}
	return StringUtil::Join(quoted, ".");
}

string TableSet::ToString() const {
	switch (parts.size()) {
	case 1:
		return "ALL TABLES IN CATALOG " + QualifiedName(parts);
	case 2:
		return "ALL TABLES IN SCHEMA " + QualifiedName(parts);
	default:
		return QualifiedName(parts);
	}
}

bool TagSelector::Matches(const vector<MetadataTag> &tags) const {
	for (auto &tag : tags) {
		if (tag.key == name && (!value || tag.value == value)) {
			return true;
		}
	}
	return false;
}

string TagSelector::ToString() const {
	auto result = SQLIdentifier::ToString(name);
	if (value) {
		result += " = " + SQLString::ToString(*value);
	}
	return result;
}

static bool AnyCatalog(const vector<TableSet> &tables, const string &catalog) {
	for (auto &table : tables) {
		if (StringUtil::CIEquals(table.parts[0], catalog)) {
			return true;
		}
	}
	return false;
}

static bool AnyTable(const vector<TableSet> &tables, const vector<string> &table) {
	for (auto &set : tables) {
		if (set.Matches(table)) {
			return true;
		}
	}
	return false;
}

static string TablesString(const vector<TableSet> &tables) {
	vector<string> result;
	for (auto &table : tables) {
		result.push_back(table.ToString());
	}
	return StringUtil::Join(result, ", ");
}

//===--------------------------------------------------------------------===//
// Masks
//===--------------------------------------------------------------------===//
string MaskOverload::ToString() const {
	auto parameter_list = SQLIdentifier::ToString(parameter);
	if (!type_name.empty()) {
		parameter_list += " " + type_name;
	}
	return "(" + parameter_list + ") -> " + expression.sql;
}

bool MaskPolicy::Matches(const vector<string> &table, const string &column,
                         optional_ptr<const vector<MetadataTag>> column_tags) const {
	if (!tables.empty() && !AnyTable(tables, table)) {
		return false;
	}
	for (auto &tag : tags) {
		if (column_tags && tag.Matches(*column_tags)) {
			return true;
		}
	}
	for (auto &name : columns) {
		if (StringUtil::CIEquals(name, column)) {
			return true;
		}
	}
	return false;
}

bool MaskPolicy::CouldMatchCatalog(const string &catalog) const {
	return tables.empty() || AnyCatalog(tables, catalog);
}

const MaskOverload &MaskPolicy::OverloadFor(const LogicalType &type) const {
	optional_ptr<const MaskOverload> by_id;
	optional_ptr<const MaskOverload> untyped;
	for (auto &overload : overloads) {
		if (overload.type_name.empty()) {
			untyped = overload;
		} else if (overload.json) {
			if (type.IsJSONType()) {
				return overload;
			}
		} else if (overload.type_id == type.id()) {
			by_id = overload;
		}
	}
	if (by_id) {
		return *by_id;
	}
	if (untyped) {
		return *untyped;
	}
	static const MaskOverload NULL_OVERLOAD = [] {
		MaskOverload overload;
		overload.parameter = "val";
		overload.expression = PolicySQL::NullExpression();
		return overload;
	}();
	return NULL_OVERLOAD;
}

string MaskPolicy::TargetString() const {
	vector<string> selected;
	for (auto &tag : tags) {
		selected.push_back(tag.ToString());
	}
	for (auto &column : columns) {
		selected.push_back(SQLIdentifier::ToString(column));
	}
	auto result = (tags.empty() ? "COLUMN " : "TAG ") + StringUtil::Join(selected, ", ");
	if (!tables.empty()) {
		result += " IN " + TablesString(tables);
	}
	return result;
}

string MaskPolicy::BodyString() const {
	vector<string> result;
	for (auto &overload : overloads) {
		result.push_back(overload.ToString());
	}
	return StringUtil::Join(result, ", ");
}

//===--------------------------------------------------------------------===//
// Row filters
//===--------------------------------------------------------------------===//
bool RowFilterPolicy::Matches(const vector<string> &table) const {
	return AnyTable(tables, table);
}

bool RowFilterPolicy::CouldMatchCatalog(const string &catalog) const {
	return AnyCatalog(tables, catalog);
}

string RowFilterPolicy::TargetString() const {
	return TablesString(tables);
}

string RowFilterPolicy::BodyString() const {
	return filter.sql;
}

//===--------------------------------------------------------------------===//
// The policies of a connection
//===--------------------------------------------------------------------===//
bool AccessPolicies::CouldMatchCatalog(const string &catalog) const {
	for (auto &mask : masks) {
		if (mask.CouldMatchCatalog(catalog)) {
			return true;
		}
	}
	for (auto &filter : row_filters) {
		if (filter.CouldMatchCatalog(catalog)) {
			return true;
		}
	}
	return false;
}

bool AccessPolicies::HasPolicy(const string &name) const {
	for (auto &mask : masks) {
		if (StringUtil::CIEquals(mask.name, name)) {
			return true;
		}
	}
	for (auto &filter : row_filters) {
		if (StringUtil::CIEquals(filter.name, name)) {
			return true;
		}
	}
	return false;
}

//===--------------------------------------------------------------------===//
// The `visible` allow-list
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

static string GetString(const JSONValue &value, const string &what) {
	if (!value.IsString()) {
		PolicyError::InvalidSetting(StringUtil::Format("%s must be a string, not %s", what, JSONTypeName(value)));
	}
	return value.GetString();
}

static string GetNonEmptyString(const JSONValue &value, const string &what) {
	auto result = GetString(value, what);
	if (result.empty()) {
		PolicyError::InvalidSetting(StringUtil::Format("%s cannot be empty", what));
	}
	return result;
}

static void RequireObject(const JSONValue &value, const string &what) {
	if (!value.IsObject()) {
		PolicyError::InvalidSetting(StringUtil::Format("%s must be an object, not %s", what, JSONTypeName(value)));
	}
}

//! The members of a JSON object, refusing unknown and duplicate keys
class JSONObject {
public:
	JSONObject(const JSONValue &object, string what_p, const unordered_set<string> &allowed) : what(std::move(what_p)) {
		RequireObject(object, what);
		object.IterateObject([&](const string &key, JSONValue value) {
			if (allowed.find(key) == allowed.end()) {
				PolicyError::InvalidSetting(StringUtil::Format("unknown field \"%s\" in %s", key, what));
			}
			if (!members.emplace(key, value).second) {
				PolicyError::InvalidSetting(StringUtil::Format("duplicate field \"%s\" in %s", key, what));
			}
		});
	}

	optional_ptr<const JSONValue> Get(const string &field) const {
		auto entry = members.find(field);
		return entry == members.end() ? nullptr : &entry->second;
	}

	const JSONValue &Require(const string &field) const {
		auto value = Get(field);
		if (!value) {
			PolicyError::InvalidSetting(StringUtil::Format("missing field \"%s\" in %s", field, what));
		}
		return *value;
	}

private:
	string what;
	unordered_map<string, JSONValue> members;
};

//! A tag selector. `owner` describes what it belongs to, for error messages (`policy "name"`)
static TagSelector ParseTag(const JSONValue &value, const string &owner) {
	JSONObject members(value, "the tag selector of " + owner, {"name", "value"});
	TagSelector tag;
	tag.name = GetNonEmptyString(members.Require("name"), "the tag name of " + owner);
	auto tag_value = members.Get("value");
	if (tag_value) {
		tag.value = GetString(*tag_value, "the tag value of " + owner);
	}
	return tag;
}

//! The `visible` allow-list: a non-empty array of selectors, each an object with exactly one of "catalogs",
//! "schemas", "tables" (lists of names) or "tag"
static shared_ptr<const VisibleObjects> ParseVisible(const JSONValue &value) {
	if (!value.IsArray()) {
		PolicyError::InvalidSetting(StringUtil::Format("\"visible\" must be an array, not %s", JSONTypeName(value)));
	}
	static const pair<const char *, idx_t> NAME_SELECTORS[] = {{"catalogs", 1}, {"schemas", 2}, {"tables", 3}};
	auto result = make_shared_ptr<VisibleObjects>();
	idx_t index = 0;
	value.IterateArray([&](JSONValue entry) {
		index++;
		auto what = StringUtil::Format("entry %llu of \"visible\"", static_cast<uint64_t>(index));
		JSONObject members(entry, what, {"catalogs", "schemas", "tables", "tag"});
		idx_t selectors = members.Get("tag") ? 1 : 0;
		for (auto &selector : NAME_SELECTORS) {
			selectors += members.Get(selector.first) ? 1 : 0;
		}
		if (selectors == 0) {
			PolicyError::InvalidSetting(StringUtil::Format(
			    "%s has no selector: give one of \"catalogs\", \"schemas\", \"tables\" or \"tag\"", what));
		}
		if (selectors > 1) {
			PolicyError::InvalidSetting(StringUtil::Format("%s has more than one selector", what));
		}
		auto tag = members.Get("tag");
		if (tag) {
			result->tags.push_back(ParseTag(*tag, what));
			return;
		}
		for (auto &selector : NAME_SELECTORS) {
			auto list = members.Get(selector.first);
			if (!list) {
				continue;
			}
			if (!list->IsArray()) {
				PolicyError::InvalidSetting(StringUtil::Format("\"%s\" of %s must be an array of names, not %s",
				                                               selector.first, what, JSONTypeName(*list)));
			}
			idx_t names = 0;
			list->IterateArray([&](JSONValue name_value) {
				names++;
				auto text =
				    GetNonEmptyString(name_value, StringUtil::Format("a name in \"%s\" of %s", selector.first, what));
				result->Add(QualifiedObjectName::Parse(text, selector.second, what).parts);
			});
			if (names == 0) {
				PolicyError::InvalidSetting(StringUtil::Format("\"%s\" of %s cannot be empty", selector.first, what));
			}
		}
	});
	if (index == 0) {
		PolicyError::InvalidSetting("\"visible\" cannot be empty");
	}
	// built-in functions, and what the session creates for itself
	result->Add({SYSTEM_CATALOG});
	result->Add({TEMP_CATALOG});
	return std::move(result);
}

void VisibleObjects::Add(const vector<string> &parts) {
	D_ASSERT(parts.size() >= 1 && parts.size() <= 3);
	auto catalog = QualifiedObjectName::Key({parts[0]});
	if (parts.size() == 1) {
		catalogs.insert(catalog);
		return;
	}
	catalog_parents.insert(catalog);
	auto schema = QualifiedObjectName::Key({parts[0], parts[1]});
	if (parts.size() == 2) {
		schemas.insert(schema);
		return;
	}
	schema_parents.insert(schema);
	entries.insert(QualifiedObjectName::Key(parts));
}

bool VisibleObjects::CatalogListed(const string &catalog) const {
	auto key = QualifiedObjectName::Key({catalog});
	return catalogs.count(key) || catalog_parents.count(key);
}

bool VisibleObjects::SchemaListed(const string &catalog, const string &schema) const {
	return SchemaFullyListed(catalog, schema) || schema_parents.count(QualifiedObjectName::Key({catalog, schema}));
}

bool VisibleObjects::EntryListed(const string &catalog, const string &schema, const string &name) const {
	return SchemaFullyListed(catalog, schema) || entries.count(QualifiedObjectName::Key({catalog, schema, name}));
}

bool VisibleObjects::CatalogFullyListed(const string &catalog) const {
	return catalogs.count(QualifiedObjectName::Key({catalog}));
}

bool VisibleObjects::SchemaFullyListed(const string &catalog, const string &schema) const {
	return CatalogFullyListed(catalog) || schemas.count(QualifiedObjectName::Key({catalog, schema}));
}

shared_ptr<const VisibleObjects> VisibleObjects::ParseSetting(const string &json) {
	JSONParseError error;
	auto document = JSONDocument::TryParse(json.c_str(), json.size(), error);
	if (!document) {
		PolicyError::InvalidSetting(StringUtil::Format("not valid JSON (%s at position %llu)", error.message,
		                                               static_cast<uint64_t>(error.position)));
	}
	JSONObject members(document->GetRoot(), "the value", {"visible"});
	return ParseVisible(members.Require("visible"));
}

} // namespace duckdb
