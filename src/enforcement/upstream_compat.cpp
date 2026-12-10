#include "upstream_compat.hpp"

#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/common/enum_util.hpp"
#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/common/exception/catalog_exception.hpp"
#include "duckdb/parser/constraint.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression_binder.hpp"

namespace duckdb {

namespace UpstreamCompat {

CatalogException MissingSchemaOfEntry(CatalogType type, const vector<string> &schema, const string &name,
                                      QueryLocation location) {
	auto schema_name = StringUtil::Join(schema, ".");
	return CatalogException(
	    Exception::InitializeExtraInfo(location),
	    StringUtil::Format("%s with name \"%s\" does not exist because schema \"%s\" does not exist.",
	                       CatalogTypeToString(type), schema_name + "." + name, schema_name));
}

CatalogException NotACatalogOrSchema(const Identifier &root) {
	return CatalogException("%s is not a catalog or schema", root);
}

CatalogException MissingSearchPath(CatalogSetPathType set_type, const string &path) {
	return CatalogException("%s: No catalog + schema named \"%s\" found.",
	                        set_type == CatalogSetPathType::SET_SCHEMA ? "SET schema" : "SET search_path", path);
}

CatalogException MissingShowSetting(const string &name) {
	return CatalogException("Setting with name \"%s\" does not exist", name);
}

BinderException MissingCatalog(CatalogFunctionError error, const string &name) {
	switch (error) {
	case CatalogFunctionError::DUCKLAKE:
		return BinderException("Failed to find attached database \"%s\"", name);
	case CatalogFunctionError::CATALOG:
		break;
	}
	return BinderException("Catalog %s does not exist!", Identifier(name));
}

string WithoutSuggestions(const string &message) {
	auto suggestion = message.find("\nDid you mean");
	return suggestion == string::npos ? message : message.substr(0, suggestion);
}

vector<CatalogSearchEntry> ViewSearchPath(SchemaCatalogEntry &schema) {
	auto &catalog = schema.ParentCatalog();
	vector<CatalogSearchEntry> search_path;
	search_path.push_back(CatalogSearchEntry::FromSchemaPath(catalog.GetName(), schema.GetSchemaPath()));
	search_path.emplace_back(catalog.GetName(), Identifier(INVALID_SCHEMA), true);
	return search_path;
}

void BindTableDefinition(Binder &binder, SchemaCatalogEntry &schema, const CreateTableInfo &definition) {
	auto table = unique_ptr_cast<CreateInfo, CreateTableInfo>(definition.Copy());
	auto &columns = table->columns;
	for (auto &column : columns.Logical()) {
		if (column.Type().id() == LogicalTypeId::UNBOUND) {
			binder.BindLogicalType(columns.GetColumnMutable(column.Logical()).TypeMutable());
		}
	}
	vector<Identifier> names;
	vector<LogicalType> types;
	for (auto &column : columns.Logical()) {
		names.push_back(column.Name());
		types.push_back(column.Type());
	}
	auto table_index = binder.GenerateTableIndex();
	binder.bind_context.AddGenericBinding(table_index, table->GetTableName(), names, types);
	for (auto &column : columns.Logical()) {
		if (column.Generated()) {
			ExpressionBinder expression_binder(binder, binder.context);
			auto expression = column.GeneratedExpression().Copy();
			expression_binder.Bind(expression);
		}
	}
	vector<unique_ptr<Constraint>> checks;
	for (auto &constraint : table->constraints) {
		if (constraint->type == ConstraintType::CHECK) {
			checks.push_back(constraint->Copy());
		}
	}
	binder.BindConstraints(checks, table->GetTableName(), columns);
	vector<unique_ptr<Expression>> defaults;
	for (auto &column : columns.Physical()) {
		if (column.HasDefaultValue()) {
			binder.BindDefaultValue(column, defaults, schema.ParentCatalog().GetName().GetIdentifierName(),
			                        schema.GetSchemaPath());
		}
	}
}

int64_t BuiltInTypeOid(const string &logical_type) {
	// the oid of a built-in type is its LogicalTypeId, which the logical_type column names
	return NumericCast<int64_t>(EnumUtil::FromString<LogicalTypeId>(logical_type));
}

} // namespace UpstreamCompat

} // namespace duckdb
