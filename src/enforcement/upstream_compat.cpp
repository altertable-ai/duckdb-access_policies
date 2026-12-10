#include "upstream_compat.hpp"

#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/common/enum_util.hpp"
#include "duckdb/common/exception/binder_exception.hpp"
#include "duckdb/common/exception/catalog_exception.hpp"
#include "duckdb/parser/constraint.hpp"
#include "duckdb/parser/parsed_data/alter_info.hpp"
#include "duckdb/parser/parsed_data/alter_table_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/execution/expression_executor.hpp"
#include "duckdb/parser/tableref/at_clause.hpp"
#include "duckdb/planner/expression_binder.hpp"
#include "duckdb/planner/expression_binder/constant_binder.hpp"
#include "duckdb/planner/tableref/bound_at_clause.hpp"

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

optional<CatalogType> CatalogTypeOfName(const string &type_name) {
	static constexpr CatalogType TYPES[] = {CatalogType::TABLE_ENTRY,
	                                        CatalogType::VIEW_ENTRY,
	                                        CatalogType::SCALAR_FUNCTION_ENTRY,
	                                        CatalogType::MACRO_ENTRY,
	                                        CatalogType::AGGREGATE_FUNCTION_ENTRY,
	                                        CatalogType::TABLE_FUNCTION_ENTRY,
	                                        CatalogType::TABLE_MACRO_ENTRY,
	                                        CatalogType::TYPE_ENTRY,
	                                        CatalogType::SEQUENCE_ENTRY,
	                                        CatalogType::SCHEMA_ENTRY};
	for (auto type : TYPES) {
		if (CatalogTypeToString(type) == type_name) {
			return type;
		}
	}
	return optional<CatalogType>();
}

vector<CatalogSearchEntry> ViewSearchPath(SchemaCatalogEntry &schema) {
	auto &catalog = schema.ParentCatalog();
	vector<CatalogSearchEntry> search_path;
	search_path.push_back(CatalogSearchEntry::FromSchemaPath(catalog.GetName(), schema.GetSchemaPath()));
	search_path.emplace_back(catalog.GetName(), Identifier(INVALID_SCHEMA), true);
	return search_path;
}

namespace {

//! Makes the columns referable by name, as the columns of the table named `table`
void BindColumnsAsTable(Binder &binder, const Identifier &table, const ColumnList &columns) {
	vector<Identifier> names;
	vector<LogicalType> types;
	for (auto &column : columns.Logical()) {
		names.push_back(column.Name());
		types.push_back(column.Type());
	}
	binder.bind_context.AddGenericBinding(binder.GenerateTableIndex(), table, names, types);
}

void BindDefault(Binder &binder, SchemaCatalogEntry &schema, const ColumnDefinition &column) {
	vector<unique_ptr<Expression>> defaults;
	binder.BindDefaultValue(column, defaults, schema.ParentCatalog().GetName().GetIdentifierName(),
	                        schema.GetSchemaPath());
}

} // namespace

void BindTableDefinition(Binder &binder, SchemaCatalogEntry &schema, const CreateTableInfo &definition) {
	auto table = unique_ptr_cast<CreateInfo, CreateTableInfo>(definition.Copy());
	auto &columns = table->columns;
	for (auto &column : columns.Logical()) {
		if (column.Type().id() == LogicalTypeId::UNBOUND) {
			binder.BindLogicalType(columns.GetColumnMutable(column.Logical()).TypeMutable());
		}
	}
	BindColumnsAsTable(binder, table->GetTableName(), columns);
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
	for (auto &column : columns.Physical()) {
		if (column.HasDefaultValue()) {
			BindDefault(binder, schema, column);
		}
	}
}

void BindAlterDefinition(Binder &binder, TableCatalogEntry &table, const AlterTableInfo &alter) {
	auto &schema = table.ParentSchema();
	switch (alter.alter_table_type) {
	case AlterTableType::ADD_COLUMN: {
		auto column = alter.Cast<AddColumnInfo>().new_column.Copy();
		binder.BindLogicalType(column.TypeMutable());
		if (column.HasDefaultValue()) {
			BindDefault(binder, schema, column);
		}
		return;
	}
	case AlterTableType::SET_DEFAULT: {
		auto &set_default = alter.Cast<SetDefaultInfo>();
		if (!set_default.expression || set_default.column_path.size() != 1) {
			return;
		}
		auto &existing = table.GetColumns().GetColumn(set_default.column_path[0]);
		ColumnDefinition column(existing.Name(), existing.Type());
		column.SetDefaultValue(set_default.expression->Copy());
		BindDefault(binder, schema, column);
		return;
	}
	case AlterTableType::ALTER_COLUMN_TYPE: {
		auto &change = alter.Cast<ChangeColumnTypeInfo>();
		auto type = change.target_type;
		binder.BindLogicalType(type);
		if (change.expression) {
			BindColumnsAsTable(binder, table.name, table.GetColumns());
			ExpressionBinder expression_binder(binder, binder.context);
			auto expression = change.expression->Copy();
			expression_binder.Bind(expression);
		}
		return;
	}
	default:
		// the other alterations add no type, default or conversion
		return;
	}
}

optional_ptr<CatalogEntry> FindOwner(ClientContext &context, CatalogEntry &sequence, const ChangeOwnershipInfo &info) {
	auto &catalog = sequence.ParentCatalog();
	auto schema = catalog.GetSchema(context, info.owner_schema, OnEntryNotFound::RETURN_NULL);
	if (!schema) {
		return nullptr;
	}
	auto transaction = catalog.GetCatalogTransaction(context);
	for (auto type : {CatalogType::TABLE_ENTRY, CatalogType::SEQUENCE_ENTRY}) {
		auto owner = schema->GetEntry(transaction, type, info.owner_name);
		if (owner) {
			return owner;
		}
	}
	return nullptr;
}

CatalogException MissingOwner(const ChangeOwnershipInfo &info) {
	return CatalogException("CatalogElement \"%s.%s\" does not exist!", info.owner_schema.GetIdentifierName(),
	                        info.owner_name.GetIdentifierName());
}

CatalogEntry &LookupSequence(Binder &binder, const QualifiedName &name) {
	auto &retriever = binder.EntryRetriever();
	EntryLookupInfo lookup(CatalogType::SEQUENCE_ENTRY, Binder::BindTableName(retriever, name));
	return *retriever.GetEntry(lookup);
}

int64_t BuiltInTypeOid(const string &logical_type) {
	// the oid of a built-in type is its LogicalTypeId, which the logical_type column names
	return NumericCast<int64_t>(EnumUtil::FromString<LogicalTypeId>(logical_type));
}

unique_ptr<BoundAtClause> BindAtClause(ClientContext &context, const AtClause &at_clause) {
	auto copy = at_clause.Copy();
	auto binder = Binder::CreateBinder(context);
	ConstantBinder constant_binder(*binder, context, "AT clause");
	auto expression = constant_binder.Bind(copy->ExpressionMutable());
	auto value = ExpressionExecutor::EvaluateScalar(context, *expression);
	return make_uniq<BoundAtClause>(copy->Unit(), std::move(value));
}

} // namespace UpstreamCompat

} // namespace duckdb
