#include "visibility.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry_retriever.hpp"
#include "duckdb/common/exception/catalog_exception.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/parser/qualified_name.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_secure_view.hpp"

namespace duckdb {

namespace {

bool AlwaysVisible(const string &catalog) {
	auto lower = StringUtil::Lower(catalog);
	return lower == "system" || lower == "temp";
}

bool CatalogVisible(const VisibleObjects &visible, const string &catalog) {
	return AlwaysVisible(catalog) || visible.CatalogListed(catalog);
}

bool SchemaVisible(const VisibleObjects &visible, const string &catalog, const string &schema) {
	return AlwaysVisible(catalog) || visible.SchemaListed(catalog, schema);
}

bool EntryVisible(const VisibleObjects &visible, const string &catalog, const string &schema, const string &name) {
	return AlwaysVisible(catalog) || visible.EntryListed(catalog, schema, name);
}

} // namespace

namespace Visibility {

bool IsVisible(const VisibleObjects &visible, CatalogEntry &entry) {
	auto &catalog = entry.ParentCatalog();
	if (catalog.IsSystemCatalog() || catalog.IsTemporaryCatalog()) {
		return true;
	}
	auto catalog_name = catalog.GetName().GetIdentifierName();
	if (entry.type == CatalogType::SCHEMA_ENTRY) {
		return SchemaVisible(visible, catalog_name, entry.name.GetIdentifierName());
	}
	auto &schema = entry.ParentSchema();
	return EntryVisible(visible, catalog_name, schema.name.GetIdentifierName(), entry.name.GetIdentifierName());
}

CatalogException MissingEntry(CatalogEntry &entry) {
	// a lookup of a table finds views too, and the error names what was looked up
	auto type = entry.type == CatalogType::VIEW_ENTRY ? CatalogType::TABLE_ENTRY : entry.type;
	auto name = entry.name.GetIdentifierName();
	auto extra_info = Exception::InitializeExtraInfo("MISSING_ENTRY", QueryLocation());
	extra_info["name"] = name;
	extra_info["type"] = CatalogTypeToString(type);
	return CatalogException(extra_info,
	                        StringUtil::Format("%s with name %s does not exist!", CatalogTypeToString(type), name));
}

void CheckLookups(Binder &binder, shared_ptr<const VisibleObjects> visible) {
	binder.SetCatalogLookupCallback([visible](CatalogEntry &entry) {
		if (!IsVisible(*visible, entry)) {
			throw MissingEntry(entry);
		}
	});
}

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
	explicit VisibleData(shared_ptr<const VisibleObjects> visible_p) : visible(std::move(visible_p)) {
	}
	shared_ptr<const VisibleObjects> visible;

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
			visible = CatalogVisible(*data.visible, parts[0]);
		} else if (parts.size() == 2) {
			visible = SchemaVisible(*data.visible, parts[0], parts[1]);
		} else {
			visible = EntryVisible(*data.visible, parts[0], parts[1], parts[2]);
		}
		result.SetValue(row, Value::BOOLEAN(visible));
	}
}

} // namespace

bool ProtectListing(Binder &binder, shared_ptr<const VisibleObjects> visible, unique_ptr<LogicalOperator> &slot) {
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
	                                                    make_uniq<VisibleData>(std::move(visible)));
	auto filter = make_uniq<LogicalFilter>(std::move(condition));
	filter->children.push_back(std::move(slot));
	filter->ResolveOperatorTypes();
	slot = make_uniq<LogicalSecureView>("access_policies: visible objects of " + function_name, std::move(filter));
	return true;
}

void CheckNamedTable(ClientContext &context, const VisibleObjects &visible, const string &function,
                     const vector<Value> &inputs) {
	if (function != "pragma_table_info" && function != "pragma_show") {
		return;
	}
	if (inputs.empty() || inputs[0].IsNull()) {
		return;
	}
	QualifiedName qname;
	string error;
	if (!QualifiedName::TryParse(inputs[0].ToString(), qname, error)) {
		return;
	}
	CatalogEntryRetriever retriever(context);
	qname = Binder::BindTableName(retriever, qname);
	auto entry = Catalog::GetEntry(context, EntryLookupInfo(CatalogType::TABLE_ENTRY, qname), OnEntryNotFound::RETURN_NULL);
	if (entry && !IsVisible(visible, *entry)) {
		throw MissingEntry(*entry);
	}
}

} // namespace Visibility

} // namespace duckdb
