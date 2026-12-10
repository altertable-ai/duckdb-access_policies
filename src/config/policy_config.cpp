#include "policy_config.hpp"

#include "duckdb/catalog/default/default_types.hpp"
#include "duckdb/common/json_document.hpp"
#include "duckdb/common/string_util.hpp"

namespace duckdb {

//===--------------------------------------------------------------------===//
// Selectors
//===--------------------------------------------------------------------===//
bool TagSelector::Matches(const vector<MetadataTag> &tags) const {
	for (auto &tag : tags) {
		if (tag.key == name && (!value || tag.value == value)) {
			return true;
		}
	}
	return false;
}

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

void Selector::AddObject(QualifiedObjectName name) {
	object_keys.insert(QualifiedObjectName::Key(name.parts));
	objects.push_back(std::move(name));
}

bool Selector::Matches(const vector<string> &object, optional_ptr<const vector<MetadataTag>> tags) const {
	if (tag) {
		return tags && tag->Matches(*tags);
	}
	return object_keys.count(QualifiedObjectName::Key(object)) > 0;
}

bool Selector::CouldMatchCatalog(const string &catalog) const {
	if (tag) {
		return true;
	}
	for (auto &name : objects) {
		if (StringUtil::CIEquals(name.parts[0], catalog)) {
			return true;
		}
	}
	return false;
}

bool AccessPolicies::CouldMatchCatalog(const string &catalog) const {
	for (auto &mask : masks) {
		if (mask.selector.CouldMatchCatalog(catalog)) {
			return true;
		}
	}
	for (auto &filter : row_filters) {
		if (filter.selector.CouldMatchCatalog(catalog)) {
			return true;
		}
	}
	return false;
}

//===--------------------------------------------------------------------===//
// Mask expressions per type
//===--------------------------------------------------------------------===//
static constexpr const char *JSON_TYPE_KEY = "JSON";

//! Whether a column can have the type: the binder's pseudo types are not maskable
static bool IsMaskableTypeId(LogicalTypeId id) {
	switch (id) {
	case LogicalTypeId::INVALID:
	case LogicalTypeId::SQLNULL:
	case LogicalTypeId::UNKNOWN:
	case LogicalTypeId::ANY:
	case LogicalTypeId::UNBOUND:
	case LogicalTypeId::STRING_LITERAL:
	case LogicalTypeId::INTEGER_LITERAL:
		return false;
	default:
		return true;
	}
}

const PolicyExpression &MaskPolicy::ExpressionFor(const LogicalType &type) const {
	if (json && type.IsJSONType()) {
		return *json;
	}
	auto entry = by_type.find(type.id());
	return entry == by_type.end() ? default_expression : entry->second;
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

static Selector ParseSelector(const JSONObject &members, const string &objects_field, idx_t parts,
                              const string &policy_name) {
	auto tag = members.Get("tag");
	auto objects = members.Get(objects_field);
	if (!tag && !objects) {
		PolicyError::InvalidSetting(StringUtil::Format("policy \"%s\" has no selector: give either \"tag\" or \"%s\"",
		                                               policy_name, objects_field));
	}
	if (tag && objects) {
		PolicyError::InvalidSetting(
		    StringUtil::Format("policy \"%s\" has more than one selector: give either \"tag\" or \"%s\", not both",
		                       policy_name, objects_field));
	}
	Selector selector;
	if (tag) {
		selector.tag = ParseTag(*tag, "policy \"" + policy_name + "\"");
		return selector;
	}
	if (!objects->IsArray()) {
		PolicyError::InvalidSetting(StringUtil::Format("\"%s\" of policy \"%s\" must be an array of names, not %s",
		                                               objects_field, policy_name, JSONTypeName(*objects)));
	}
	objects->IterateArray([&](JSONValue entry) {
		auto text = GetNonEmptyString(entry, "a name in \"" + objects_field + "\" of policy \"" + policy_name + "\"");
		selector.AddObject(QualifiedObjectName::Parse(text, parts, "policy \"" + policy_name + "\""));
	});
	if (selector.objects.empty()) {
		PolicyError::InvalidSetting(
		    StringUtil::Format("\"%s\" of policy \"%s\" cannot be empty: give a selector", objects_field, policy_name));
	}
	return selector;
}

//! The type id a `by_type` key names
static LogicalTypeId ParseTypeKey(const string &key, const string &policy_name) {
	auto id = DefaultTypeGenerator::GetDefaultType(Identifier(key));
	if (!IsMaskableTypeId(id)) {
		PolicyError::InvalidSetting(
		    StringUtil::Format("mask \"%s\": unknown type \"%s\" in \"by_type\"", policy_name, key));
	}
	return id;
}

static MaskPolicy ParseMask(ClientContext &context, const JSONValue &value, idx_t index) {
	auto what = StringUtil::Format("entry %llu of \"masks\"", index + 1);
	JSONObject members(value, what, {"name", "tag", "columns", "by_type", "default"});
	MaskPolicy mask;
	mask.name = GetNonEmptyString(members.Require("name"), "the name of " + what);
	mask.selector = ParseSelector(members, "columns", 4, mask.name);

	auto by_type = members.Get("by_type");
	if (by_type) {
		auto types_what = StringUtil::Format("\"by_type\" of mask \"%s\"", mask.name);
		RequireObject(*by_type, types_what);
		by_type->IterateObject([&](const string &key, JSONValue expression_value) {
			auto expression = PolicySQL::PrepareMask(
			    context, GetNonEmptyString(expression_value, "the expression for " + key + " in " + types_what),
			    mask.name);
			bool added;
			string type_name;
			if (StringUtil::CIEquals(key, JSON_TYPE_KEY)) {
				added = !mask.json;
				mask.json = std::move(expression);
				type_name = JSON_TYPE_KEY;
			} else {
				auto id = ParseTypeKey(key, mask.name);
				added = mask.by_type.emplace(id, std::move(expression)).second;
				type_name = LogicalTypeIdToString(id);
			}
			if (!added) {
				PolicyError::InvalidSetting(
				    StringUtil::Format("%s has more than one key for type %s", types_what, type_name));
			}
		});
	}
	auto default_expression = members.Get("default");
	auto default_sql = default_expression
	                       ? GetNonEmptyString(*default_expression, "\"default\" of mask \"" + mask.name + "\"")
	                       : string("NULL");
	mask.default_expression = PolicySQL::PrepareMask(context, default_sql, mask.name);
	return mask;
}

static RowFilterPolicy ParseRowFilter(ClientContext &context, const JSONValue &value, idx_t index) {
	auto what = StringUtil::Format("entry %llu of \"row_filters\"", index + 1);
	JSONObject members(value, what, {"name", "tag", "tables", "filter"});
	RowFilterPolicy filter;
	filter.name = GetNonEmptyString(members.Require("name"), "the name of " + what);
	filter.selector = ParseSelector(members, "tables", 3, filter.name);
	filter.filter = PolicySQL::PrepareFilter(
	    context, GetNonEmptyString(members.Require("filter"), "\"filter\" of row filter \"" + filter.name + "\""),
	    filter.name);
	return filter;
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
	if (SchemaFullyListed(catalog, schema)) {
		return true;
	}
	if (unresolved_catalogs.count(QualifiedObjectName::Key({catalog}))) {
		return false;
	}
	auto key = QualifiedObjectName::Key({catalog, schema, name});
	return entries.count(key) && !hidden_entries.count(key);
}

bool VisibleObjects::CatalogFullyListed(const string &catalog) const {
	return catalogs.count(QualifiedObjectName::Key({catalog}));
}

bool VisibleObjects::SchemaFullyListed(const string &catalog, const string &schema) const {
	return CatalogFullyListed(catalog) || schemas.count(QualifiedObjectName::Key({catalog, schema}));
}

template <class POLICY>
static vector<POLICY> ParseList(ClientContext &context, const JSONValue &value, const string &list,
                                POLICY (*parse)(ClientContext &context, const JSONValue &value, idx_t index)) {
	if (!value.IsArray()) {
		PolicyError::InvalidSetting(StringUtil::Format("\"%s\" must be an array, not %s", list, JSONTypeName(value)));
	}
	vector<POLICY> result;
	value.IterateArray([&](JSONValue entry) { result.push_back(parse(context, entry, result.size())); });
	return result;
}

shared_ptr<const AccessPolicies> AccessPolicies::Parse(ClientContext &context, const string &json) {
	JSONParseError error;
	auto document = JSONDocument::TryParse(json.c_str(), json.size(), error);
	if (!document) {
		PolicyError::InvalidSetting(StringUtil::Format("not valid JSON (%s at position %llu)", error.message,
		                                               static_cast<uint64_t>(error.position)));
	}
	JSONObject members(document->GetRoot(), "the value",
	                   {"principal", "attributes", "masks", "row_filters", "visible"});

	auto result = make_shared_ptr<AccessPolicies>();
	auto principal = members.Get("principal");
	if (principal && !principal->IsNull()) {
		result->principal = GetString(*principal, "\"principal\"");
	}
	auto attributes = members.Get("attributes");
	if (attributes) {
		RequireObject(*attributes, "\"attributes\"");
		attributes->IterateObject([&](const string &key, JSONValue value) {
			if (result->attributes.find(key) != result->attributes.end()) {
				PolicyError::InvalidSetting(StringUtil::Format("duplicate attribute \"%s\"", key));
			}
			if (value.IsNull()) {
				// a NULL attribute is the same as a missing one
				return;
			}
			result->attributes[key] = GetString(value, "attribute \"" + key + "\"");
		});
	}
	auto masks = members.Get("masks");
	if (masks) {
		result->masks = ParseList<MaskPolicy>(context, *masks, "masks", ParseMask);
	}
	auto row_filters = members.Get("row_filters");
	if (row_filters) {
		result->row_filters = ParseList<RowFilterPolicy>(context, *row_filters, "row_filters", ParseRowFilter);
	}
	auto visible = members.Get("visible");
	if (visible) {
		result->visible = ParseVisible(*visible);
	}

	unordered_set<string> names;
	auto check_name = [&](const string &name) {
		if (!names.insert(name).second) {
			PolicyError::InvalidSetting(StringUtil::Format("duplicate policy name \"%s\"", name));
		}
	};
	for (auto &mask : result->masks) {
		check_name(mask.name);
	}
	for (auto &filter : result->row_filters) {
		check_name(filter.name);
	}
	return std::move(result);
}

} // namespace duckdb
