#include "visibility.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry_retriever.hpp"
#include "duckdb/common/exception/catalog_exception.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_data.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/parser/parsed_data/drop_info.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/parser/statement/drop_statement.hpp"
#include "duckdb/parser/tableref.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_secure_view.hpp"
#include "ducklake_metadata.hpp"
#include "enforcement_context.hpp"
#include "session_state.hpp"
#include "visibility_errors.hpp"

namespace duckdb {

namespace {

//! The system and temp catalogs: built-in functions, and what the session creates for itself
bool AlwaysVisible(const string &catalog) {
	return StringUtil::CIEquals(catalog, SYSTEM_CATALOG) || StringUtil::CIEquals(catalog, TEMP_CATALOG);
}

string Key(const vector<string> &parts) {
	return QualifiedObjectName::Key(parts);
}

//! Whether an error is one to let through rather than handle (an interrupt, or a bug)
bool MustRethrow(const std::exception &ex) {
	ErrorData error(ex);
	return error.Type() == ExceptionType::INTERRUPT || error.Type() == ExceptionType::FATAL ||
	       error.Type() == ExceptionType::INTERNAL;
}

//! The type a lookup of an entry asks for: a lookup of a table finds views too, and names what was looked up
CatalogType LookupType(CatalogType type) {
	return type == CatalogType::VIEW_ENTRY ? CatalogType::TABLE_ENTRY : type;
}

//! The error for an entry that is not visible. Its extra info marks it, so that the rebind can raise in its place the
//! error that DuckDB raises for a missing entry
CatalogException HiddenEntryError(CatalogType type, const string &name) {
	auto extra_info = Exception::InitializeExtraInfo(VisibilityLookups::HIDDEN_ENTRY_SUBTYPE, QueryLocation());
	extra_info["name"] = name;
	extra_info["type"] = CatalogTypeToString(type);
	return CatalogException(extra_info,
	                        StringUtil::Format("%s with name %s does not exist!", CatalogTypeToString(type), name));
}

} // namespace

//===--------------------------------------------------------------------===//
// VisibleSet
//===--------------------------------------------------------------------===//
bool VisibleSet::CatalogVisible(const string &catalog) const {
	return AlwaysVisible(catalog) || names->CatalogListed(catalog) || tagged_catalogs.count(Key({catalog}));
}

bool VisibleSet::SchemaVisible(const string &catalog, const string &schema) const {
	return AlwaysVisible(catalog) || names->SchemaListed(catalog, schema) ||
	       tagged_schemas.count(Key({catalog, schema}));
}

bool VisibleSet::EntryVisible(const string &catalog, const string &schema, const string &name) const {
	return AlwaysVisible(catalog) || names->EntryListed(catalog, schema, name) ||
	       tagged_entries.count(Key({catalog, schema, name}));
}

//===--------------------------------------------------------------------===//
// Visibility
//===--------------------------------------------------------------------===//
Visibility::Visibility(ClientContext &context_p, shared_ptr<const VisibleObjects> names) : context(context_p) {
	visible.names = std::move(names);
}

bool Visibility::CatalogVisible(const string &catalog) {
	ReadTags(catalog);
	return visible.CatalogVisible(catalog);
}

bool Visibility::SchemaVisible(const string &catalog, const string &schema) {
	ReadTags(catalog);
	return visible.SchemaVisible(catalog, schema);
}

bool Visibility::EntryVisible(const string &catalog, const string &schema, const string &name) {
	ReadTags(catalog);
	return visible.EntryVisible(catalog, schema, name);
}

bool Visibility::CatalogFullyVisible(const string &catalog) const {
	return AlwaysVisible(catalog) || visible.names->CatalogFullyListed(catalog);
}

bool Visibility::SchemaFullyVisible(const string &catalog, const string &schema) const {
	return AlwaysVisible(catalog) || visible.names->SchemaFullyListed(catalog, schema);
}

bool Visibility::IsVisible(CatalogEntry &entry) {
	auto &catalog = entry.ParentCatalog();
	if (catalog.IsSystemCatalog() || catalog.IsTemporaryCatalog()) {
		return true;
	}
	auto catalog_name = catalog.GetName().GetIdentifierName();
	auto &schema = entry.type == CatalogType::SCHEMA_ENTRY ? entry.Cast<SchemaCatalogEntry>() : entry.ParentSchema();
	if (schema.GetParentSchema()) {
		// `visible` names schemas with one part
		return CatalogFullyVisible(catalog_name);
	}
	auto schema_name = schema.name.GetIdentifierName();
	if (entry.type == CatalogType::SCHEMA_ENTRY) {
		return SchemaVisible(catalog_name, schema_name);
	}
	return EntryVisible(catalog_name, schema_name, entry.name.GetIdentifierName());
}

void Visibility::AddReplacement(unique_ptr<TableRef> ref) {
	replacements.push_back(std::move(ref));
}

shared_ptr<const VisibleSet> Visibility::Freeze() {
	for (auto &database : DatabaseManager::Get(context).GetDatabases(context)) {
		if (!database->IsSystem()) {
			ReadTags(database->GetName().GetIdentifierName());
		}
	}
	return make_shared_ptr<VisibleSet>(visible);
}

void Visibility::ReadTags(const string &catalog) {
	if (visible.names->tags.empty() || !read_catalogs.insert(Key({catalog})).second) {
		return;
	}
	auto database = DatabaseManager::Get(context).GetDatabase(context, Identifier(catalog));
	if (database) {
		ReadTags(*database);
	}
}

void Visibility::ReadTags(AttachedDatabase &database) {
	if (database.IsSystem() || !DuckLakeMetadata::IsDuckLake(database.GetCatalog())) {
		return;
	}
	vector<DuckLakeEntryTags> entries;
	try {
		entries = DuckLakeMetadata::ReadEntryTags(context, database);
	} catch (std::exception &ex) {
		if (MustRethrow(ex)) {
			throw;
		}
		// when the tags can't be read, nothing is visible by its tags: failing instead would tell the entry apart
		// from a missing one
		return;
	}
	auto catalog = database.GetName().GetIdentifierName();
	for (auto &entry : entries) {
		for (auto &selector : visible.names->tags) {
			if (selector.Matches(entry.tags)) {
				visible.tagged_catalogs.insert(Key({catalog}));
				visible.tagged_schemas.insert(Key({catalog, entry.schema}));
				visible.tagged_entries.insert(Key({catalog, entry.schema, entry.name}));
				break;
			}
		}
	}
}

//===--------------------------------------------------------------------===//
// Lookups
//===--------------------------------------------------------------------===//
namespace {

//! The visibility of the statement being planned. Looked up on every use, as the binder that holds the lookup
//! callback may outlive a statement (a prepared statement)
Visibility &CurrentVisibility(ClientContext &context) {
	auto enforcement = AccessPoliciesState::Enforcement(context);
	if (!enforcement || !enforcement->visibility) {
		throw InternalException("access_policies: no visibility for the statement being planned");
	}
	return *enforcement->visibility;
}

} // namespace

namespace VisibilityLookups {

//! The schema at a path of its catalog and its (possibly nested) schema names, as DuckDB looks up an entry's schema
static optional_ptr<SchemaCatalogEntry> LookupSchema(ClientContext &context, const QualifiedName &path) {
	auto catalog = Catalog::GetCatalogEntry(context, path.Path().front());
	if (!catalog) {
		return nullptr;
	}
	return catalog->GetSchema(context, EntryLookupInfo(CatalogType::SCHEMA_ENTRY, path), OnEntryNotFound::RETURN_NULL);
}

HiddenPart FindHidden(ClientContext &context, Visibility &visibility, const QualifiedName &written, CatalogType type) {
	try {
		CatalogEntryRetriever retriever(context);
		if (type == CatalogType::SCHEMA_ENTRY) {
			auto name = Binder::ResolveCatalog(retriever, written);
			auto &catalog_name = name.Path().front();
			if (!Catalog::GetCatalogEntry(context, catalog_name)) {
				return HiddenPart::NONE;
			}
			if (!visibility.CatalogVisible(catalog_name.GetIdentifierName())) {
				return HiddenPart::SCHEMA;
			}
			auto schema = LookupSchema(context, name);
			return schema && !visibility.IsVisible(*schema) ? HiddenPart::ENTRY : HiddenPart::NONE;
		}
		auto name = Binder::BindTableName(retriever, written);
		auto lookup = [&](CatalogType lookup_type) {
			return Catalog::GetEntry(context, EntryLookupInfo(lookup_type, name), OnEntryNotFound::RETURN_NULL);
		};
		auto entry = lookup(LookupType(type));
		if (!entry && type == CatalogType::MACRO_ENTRY) {
			// DROP MACRO drops table macros too
			entry = lookup(CatalogType::TABLE_MACRO_ENTRY);
		}
		if (entry) {
			if (!visibility.IsVisible(entry->ParentSchema())) {
				return HiddenPart::SCHEMA;
			}
			return visibility.IsVisible(*entry) ? HiddenPart::NONE : HiddenPart::ENTRY;
		}
		// a missing entry: its schema or catalog may be hidden
		auto qualification = name.Parent();
		if (qualification.Path().empty()) {
			return HiddenPart::NONE;
		}
		auto schema = LookupSchema(context, qualification);
		if (schema) {
			return visibility.IsVisible(*schema) ? HiddenPart::NONE : HiddenPart::SCHEMA;
		}
		auto &catalog_name = name.Catalog();
		if (!catalog_name.empty() && Catalog::GetCatalogEntry(context, catalog_name) &&
		    !visibility.CatalogVisible(catalog_name.GetIdentifierName())) {
			return HiddenPart::SCHEMA;
		}
		return HiddenPart::NONE;
	} catch (std::exception &ex) {
		if (MustRethrow(ex)) {
			throw;
		}
		return HiddenPart::NONE;
	}
}

void Install(Binder &binder, ClientContext &context) {
	binder.SetCatalogLookupCallback([&context](CatalogEntry &entry) {
		if (!CurrentVisibility(context).IsVisible(entry)) {
			throw HiddenEntryError(LookupType(entry.type), entry.name.GetIdentifierName());
		}
	});
}

void CheckNameArgument(ClientContext &context, Visibility &visibility, const string &function,
                       const vector<Value> &inputs) {
	if (function != "pragma_table_info" && function != "pragma_show") {
		return;
	}
	if (inputs.empty() || inputs[0].IsNull()) {
		return;
	}
	QualifiedName name;
	string error;
	if (!QualifiedName::TryParse(inputs[0].ToString(), name, error)) {
		return;
	}
	auto part = FindHidden(context, visibility, name, CatalogType::TABLE_ENTRY);
	if (part != HiddenPart::NONE) {
		throw VisibilityErrors::MissingEntry(context, visibility, CatalogTypeToString(CatalogType::TABLE_ENTRY), name,
		                                     part);
	}
}

void CheckDrop(ClientContext &context, Visibility &visibility, DropStatement &statement) {
	auto &info = *statement.info;
	switch (info.type) {
	case CatalogType::SCHEMA_ENTRY:
	case CatalogType::TABLE_ENTRY:
	case CatalogType::VIEW_ENTRY:
	case CatalogType::INDEX_ENTRY:
	case CatalogType::SEQUENCE_ENTRY:
	case CatalogType::MACRO_ENTRY:
	case CatalogType::TABLE_MACRO_ENTRY:
	case CatalogType::TYPE_ENTRY:
		break;
	default:
		// the statement guard refuses the others, or they drop nothing of a catalog
		return;
	}
	auto part = FindHidden(context, visibility, info.GetQualifiedName(), info.type);
	if (part == HiddenPart::NONE) {
		return;
	}
	if (info.if_not_found == OnEntryNotFound::THROW_EXCEPTION) {
		// DROP names the type it drops, a view included
		throw VisibilityErrors::MissingEntry(context, visibility, CatalogTypeToString(info.type),
		                                     info.GetQualifiedName(), part);
	}
	// IF EXISTS: the DROP does nothing, as for a missing entry. It becomes a DEALLOCATE of a name that no prepared
	// statement has, which DuckDB binds without looking anything up, and runs as a no-op
	auto &prepared = ClientData::Get(context).prepared_statements;
	string unused = "access_policies_hidden_drop";
	for (idx_t i = 0; prepared.find(Identifier(unused)) != prepared.end(); i++) {
		unused = "access_policies_hidden_drop_" + to_string(i);
	}
	auto deallocate = make_uniq<DropInfo>();
	deallocate->type = CatalogType::PREPARED_STATEMENT;
	deallocate->SetQualifiedName(QualifiedName(Identifier(unused)));
	deallocate->if_not_found = OnEntryNotFound::RETURN_NULL;
	statement.info = std::move(deallocate);
}

} // namespace VisibilityLookups

//===--------------------------------------------------------------------===//
// Listings
//===--------------------------------------------------------------------===//
namespace {

struct ListingColumns {
	const char *catalog;
	const char *schema;
	const char *name;
};

const unordered_map<string, ListingColumns> &Listings() {
	static const unordered_map<string, ListingColumns> listings = {
	    {"duckdb_databases", {"database_name", nullptr, nullptr}},
	    {"duckdb_schemas", {"database_name", "schema_name", nullptr}},
	    {"duckdb_tables", {"database_name", "schema_name", "table_name"}},
	    {"duckdb_views", {"database_name", "schema_name", "view_name"}},
	    {"duckdb_columns", {"database_name", "schema_name", "table_name"}},
	    {"duckdb_indexes", {"database_name", "schema_name", "table_name"}},
	    {"duckdb_constraints", {"database_name", "schema_name", "table_name"}},
	    {"duckdb_sequences", {"database_name", "schema_name", "sequence_name"}},
	    {"duckdb_types", {"database_name", "schema_name", "type_name"}},
	    {"duckdb_functions", {"database_name", "schema_name", "function_name"}},
	};
	return listings;
}

struct VisibleData : public FunctionData {
	explicit VisibleData(shared_ptr<const VisibleSet> visible_p) : visible(std::move(visible_p)) {
	}
	shared_ptr<const VisibleSet> visible;

	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<VisibleData>(visible);
	}
	bool Equals(const FunctionData &other) const override {
		return visible == other.Cast<VisibleData>().visible;
	}
};

void VisibleFunction(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &data = state.expr.Cast<BoundFunctionExpression>().BindInfo()->Cast<VisibleData>();
	for (idx_t row = 0; row < args.size(); row++) {
		vector<string> parts;
		bool has_null = false;
		for (idx_t column = 0; column < args.ColumnCount(); column++) {
			auto value = args.GetValue(column, row);
			has_null = has_null || value.IsNull();
			parts.push_back(value.IsNull() ? string() : value.ToString());
		}
		bool visible;
		if (has_null) {
			visible = false;
		} else if (parts.size() == 1) {
			visible = data.visible->CatalogVisible(parts[0]);
		} else if (parts.size() == 2) {
			visible = data.visible->SchemaVisible(parts[0], parts[1]);
		} else {
			visible = data.visible->EntryVisible(parts[0], parts[1], parts[2]);
		}
		result.SetValue(row, Value::BOOLEAN(visible));
	}
}

} // namespace

namespace VisibilityListings {

bool ProtectListing(Binder &binder, Visibility &visibility, unique_ptr<LogicalOperator> &slot) {
	auto &get = slot->Cast<LogicalGet>();
	auto function_name = get.function.GetName().GetIdentifierName();
	auto entry = Listings().find(function_name);
	if (entry == Listings().end()) {
		return false;
	}
	vector<idx_t> positions;
	for (auto column_name : {entry->second.catalog, entry->second.schema, entry->second.name}) {
		if (!column_name) {
			continue;
		}
		optional_idx index;
		for (idx_t i = 0; i < get.names.size(); i++) {
			if (get.names[i].GetIdentifierName() == column_name) {
				index = i;
			}
		}
		if (!index.IsValid()) {
			throw InternalException("access_policies: %s has no column %s", function_name, column_name);
		}
		auto &column_ids = get.GetColumnIds();
		optional_idx position;
		for (idx_t i = 0; i < column_ids.size(); i++) {
			if (!column_ids[i].IsVirtualColumn() && column_ids[i].GetPrimaryIndex() == index.GetIndex()) {
				position = i;
			}
		}
		if (!position.IsValid()) {
			get.AddColumnId(index.GetIndex());
			position = get.GetColumnIds().size() - 1;
		}
		positions.push_back(position.GetIndex());
	}
	get.ResolveOperatorTypes();
	auto bindings = get.GetColumnBindings();
	vector<unique_ptr<Expression>> arguments;
	vector<LogicalType> argument_types;
	for (auto position : positions) {
		arguments.push_back(make_uniq<BoundColumnRefExpression>(get.types[position], bindings[position]));
		argument_types.push_back(get.types[position]);
	}
	ScalarFunction function("access_policies_visible", argument_types, LogicalType::BOOLEAN, VisibleFunction);
	function.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
	auto condition = make_uniq<BoundFunctionExpression>(BoundScalarFunction(function), std::move(arguments),
	                                                    make_uniq<VisibleData>(visibility.Freeze()));
	auto filter = make_uniq<LogicalFilter>(std::move(condition));
	filter->children.push_back(std::move(slot));
	filter->ResolveOperatorTypes();
	slot = make_uniq<LogicalSecureView>("access_policies: visible objects of " + function_name, std::move(filter));
	return true;
}

} // namespace VisibilityListings

} // namespace duckdb
