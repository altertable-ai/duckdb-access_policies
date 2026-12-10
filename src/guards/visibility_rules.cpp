#include "visibility_rules.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/dependency_manager.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_secure_view.hpp"
#include "function_rules.hpp"
#include "hidden_names.hpp"
#include "own_setting.hpp"
#include "policy_errors.hpp"
#include "type_oids.hpp"
#include "upstream_compat.hpp"

namespace duckdb {

namespace {

//===--------------------------------------------------------------------===//
// Arguments
//===--------------------------------------------------------------------===//
//! A table name that the function looks up outside the binder (pragma_table_info, pragma_show): a hidden table fails
//! as a missing one
void CheckNameArgument(ClientContext &context, Visibility &visibility, const Value &argument) {
	if (argument.IsNull()) {
		return;
	}
	QualifiedName name;
	string error;
	if (!QualifiedName::TryParse(argument.ToString(), name, error)) {
		// the function raises its own error
		return;
	}
	auto hidden = VisibilityLookups::FindHiddenEntry(context, visibility, name, CatalogType::TABLE_ENTRY);
	if (hidden) {
		throw HiddenNames::MissingEntry(context, visibility, CatalogType::TABLE_ENTRY, name, *hidden);
	}
}

void CheckCatalogArgument(ClientContext &context, Visibility &visibility, const VisibleRule &rule, const string &what,
                          const Value &argument) {
	if (argument.IsNull()) {
		return;
	}
	auto catalog = argument.ToString();
	if (!Catalog::GetCatalogEntry(context, Identifier(catalog))) {
		// the function raises its own error
		return;
	}
	if (!visibility.CatalogVisible(catalog)) {
		throw UpstreamCompat::MissingCatalog(rule.missing_catalog, catalog);
	}
	if (rule.whole_catalog && !visibility.CatalogFullyVisible(catalog)) {
		PolicyError::Refuse(what, rule.reason);
	}
}

//===--------------------------------------------------------------------===//
// Listings
//===--------------------------------------------------------------------===//
//! The positions, among the arguments of the filter, of the columns that name one object of a row
struct NameColumns {
	optional_idx catalog;
	optional_idx schema;
	optional_idx name;
};

//! What a listing scan keeps, frozen when it binds
struct ListingFilter {
	shared_ptr<const VisibleObjects> visible;
	//! Oids of the visible schemas
	unordered_set<int64_t> visible_schemas;
	//! Keys of (catalog, schema name) that a hidden nested schema shares: without a schema oid, a row of a schema of
	//! such a name may be one of the hidden schema
	unordered_set<string> ambiguous_schemas;
	//! Oids of the visible entries, for listings that name entries by oid
	unordered_set<int64_t> visible_entries;

	//! The positions of the arguments of the filter
	optional_idx schema_oid;
	vector<idx_t> entry_oids;
	optional_idx internal;
	vector<NameColumns> names;
};

struct ListingFilterData : public FunctionData {
	explicit ListingFilterData(shared_ptr<const ListingFilter> filter_p) : filter(std::move(filter_p)) {
	}
	shared_ptr<const ListingFilter> filter;

	unique_ptr<FunctionData> Copy() const override {
		return make_uniq<ListingFilterData>(filter);
	}
	bool Equals(const FunctionData &other) const override {
		return filter == other.Cast<ListingFilterData>().filter;
	}
};

using NameIterator = VectorIterator<string_t>;
using OidIterator = VectorIterator<int64_t>;

//! The arguments of the filter of a listing, over one chunk
class ListingRows {
public:
	ListingRows(const ListingFilter &filter_p, DataChunk &args) : filter(filter_p) {
		if (filter.schema_oid.IsValid()) {
			schema_oids = make_uniq<OidIterator>(args.data[filter.schema_oid.GetIndex()]);
		}
		for (auto column : filter.entry_oids) {
			entry_oids.push_back(make_uniq<OidIterator>(args.data[column]));
		}
		if (filter.internal.IsValid()) {
			internal = make_uniq<VectorIterator<bool>>(args.data[filter.internal.GetIndex()]);
		}
		auto iterator = [&](optional_idx column) {
			return column.IsValid() ? make_uniq<NameIterator>(args.data[column.GetIndex()]) : nullptr;
		};
		for (auto &columns : filter.names) {
			names.push_back({iterator(columns.catalog), iterator(columns.schema), iterator(columns.name)});
		}
	}

	bool Keep(idx_t row) const {
		for (auto &oids : entry_oids) {
			auto oid = (*oids)[row];
			if (!oid.IsValid() || !filter.visible_entries.count(oid.GetValue())) {
				return false;
			}
		}
		bool built_in = false;
		if (internal) {
			auto is_internal = (*internal)[row];
			built_in = is_internal.IsValid() && is_internal.GetValue();
		}
		if (schema_oids && !built_in) {
			auto oid = (*schema_oids)[row];
			if (!oid.IsValid() || !filter.visible_schemas.count(oid.GetValue())) {
				return false;
			}
		}
		for (auto &object : names) {
			if (!KeepObject(object, row, built_in)) {
				return false;
			}
		}
		return true;
	}

private:
	struct NameIterators {
		unique_ptr<NameIterator> catalog;
		unique_ptr<NameIterator> schema;
		unique_ptr<NameIterator> name;
	};

	//! Whether the object that the columns name in the row is visible
	bool KeepObject(const NameIterators &object, idx_t row, bool built_in) const {
		auto catalog = (*object.catalog)[row];
		if (!catalog.IsValid()) {
			return false;
		}
		auto catalog_name = catalog.GetValue().GetString();
		if (!filter.visible->CatalogListed(catalog_name)) {
			return false;
		}
		if (built_in || !object.schema || !(*object.schema)[row].IsValid()) {
			// a built-in entry, or a row without a schema
			return true;
		}
		auto schema_name = (*object.schema)[row].GetValue().GetString();
		if (!filter.schema_oid.IsValid() &&
		    filter.ambiguous_schemas.count(QualifiedObjectName::Key({catalog_name, schema_name}))) {
			return false;
		}
		if (!object.name) {
			return filter.visible->SchemaListed(catalog_name, schema_name);
		}
		auto name = (*object.name)[row];
		// a row without the object (a constraint without a referenced table)
		return !name.IsValid() || filter.visible->EntryListed(catalog_name, schema_name, name.GetValue().GetString());
	}

	const ListingFilter &filter;
	unique_ptr<OidIterator> schema_oids;
	vector<unique_ptr<OidIterator>> entry_oids;
	unique_ptr<VectorIterator<bool>> internal;
	vector<NameIterators> names;
};

void VisibleRows(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &filter = *state.expr.Cast<BoundFunctionExpression>().BindInfo()->Cast<ListingFilterData>().filter;
	ListingRows rows(filter, args);
	auto writer = FlatVector::Writer<bool>(result, args.size());
	for (idx_t row = 0; row < args.size(); row++) {
		writer.WriteValue(rows.Keep(row));
	}
}

//! (name) -> whether the setting of the row is not the policies' own
void VisibleSettings(DataChunk &args, ExpressionState &state, Vector &result) {
	NameIterator names(args.data[0]);
	auto writer = FlatVector::Writer<bool>(result, args.size());
	for (idx_t row = 0; row < args.size(); row++) {
		auto name = names[row];
		writer.WriteValue(!name.IsValid() || !OwnSetting::IsOwnSetting(name.GetValue().GetString()));
	}
}

//! The position of a column of the scan among its projected columns, projecting it if it is not
idx_t ProjectColumn(LogicalGet &get, const string &function, const char *column_name) {
	optional_idx index;
	for (idx_t i = 0; i < get.names.size(); i++) {
		if (get.names[i].GetIdentifierName() == column_name) {
			index = i;
		}
	}
	if (!index.IsValid()) {
		throw InternalException("access_policies: %s has no column %s", function, column_name);
	}
	auto &column_ids = get.GetColumnIds();
	for (idx_t i = 0; i < column_ids.size(); i++) {
		if (!column_ids[i].IsVirtualColumn() && column_ids[i].GetPrimaryIndex() == index.GetIndex()) {
			return i;
		}
	}
	get.AddColumnId(index.GetIndex());
	return get.GetColumnIds().size() - 1;
}

shared_ptr<ListingFilter> FreezeFilter(ClientContext &context, Visibility &visibility, const ListingRule &rule) {
	auto filter = make_shared_ptr<ListingFilter>();
	filter->visible = visibility.Freeze();
	if (rule.schema_oid || !rule.names.empty()) {
		for (auto &schema_ref : Catalog::GetAllSchemas(context)) {
			auto &schema = schema_ref.get();
			if (visibility.IsVisible(schema)) {
				filter->visible_schemas.insert(NumericCast<int64_t>(schema.oid));
			} else if (schema.GetParentSchema()) {
				filter->ambiguous_schemas.insert(QualifiedObjectName::Key(
				    {schema.ParentCatalog().GetName().GetIdentifierName(), schema.name.GetIdentifierName()}));
			}
		}
	}
	if (!rule.entry_oids.empty()) {
		// duckdb_dependencies lists the dependencies of the default catalog
		auto &catalog = Catalog::GetCatalog(context, Identifier::InvalidCatalog());
		auto dependency_manager = catalog.GetDependencyManager();
		if (dependency_manager) {
			dependency_manager->Scan(
			    context, [&](CatalogEntry &object, CatalogEntry &dependent, const DependencyDependentFlags &) {
				    for (auto entry : {&object, &dependent}) {
					    if (visibility.IsVisible(*entry)) {
						    filter->visible_entries.insert(NumericCast<int64_t>(entry->oid));
					    }
				    }
			    });
		}
	}
	return filter;
}

//! Puts the scan in `slot` under a filter that keeps the rows for which `keep` (over the columns of the scan at
//! `positions`) is true, and the filter in a secure view, so that no expression of the query runs on the rows that it
//! drops
void FilterScan(LogicalGet &get, unique_ptr<LogicalOperator> &slot, const vector<idx_t> &positions,
                const char *filter_name, scalar_function_t keep, unique_ptr<FunctionData> bind_data,
                const std::function<unique_ptr<LogicalOperator>(unique_ptr<LogicalOperator>)> &above_filter = nullptr) {
	auto name = get.function.GetName().GetIdentifierName();
	get.ResolveOperatorTypes();
	auto bindings = get.GetColumnBindings();
	vector<unique_ptr<Expression>> arguments;
	vector<LogicalType> argument_types;
	for (auto position : positions) {
		arguments.push_back(make_uniq<BoundColumnRefExpression>(get.types[position], bindings[position]));
		argument_types.push_back(get.types[position]);
	}
	ScalarFunction function(filter_name, std::move(argument_types), LogicalType::BOOLEAN, std::move(keep));
	function.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
	auto condition =
	    make_uniq<BoundFunctionExpression>(BoundScalarFunction(function), std::move(arguments), std::move(bind_data));
	auto filter = make_uniq<LogicalFilter>(std::move(condition));
	filter->children.push_back(std::move(slot));
	filter->ResolveOperatorTypes();
	unique_ptr<LogicalOperator> visible = std::move(filter);
	if (above_filter) {
		visible = above_filter(std::move(visible));
	}
	slot = make_uniq<LogicalSecureView>("access_policies: visible objects of " + name, std::move(visible));
}

void ProtectObjectListing(Binder &binder, Visibility &visibility, LogicalGet &get, const ListingRule &rule,
                          unique_ptr<LogicalOperator> &slot) {
	auto function = get.function.GetName().GetIdentifierName();
	auto filter = FreezeFilter(binder.context, visibility, rule);
	// the columns that the operators above read
	auto visible_columns = get.GetColumnIds().size();
	optional_idx type_oid;
	for (idx_t i = 0; rule.type_oid && i < visible_columns; i++) {
		auto &column_id = get.GetColumnIds()[i];
		if (!column_id.IsVirtualColumn() &&
		    get.names[column_id.GetPrimaryIndex()].GetIdentifierName() == rule.type_oid) {
			type_oid = i;
		}
	}
	auto scan_index = get.table_index;
	if (type_oid.IsValid()) {
		get.table_index = binder.GenerateTableIndex();
	}
	// the arguments of the filter, in the order of the ListingFilter positions
	vector<idx_t> projected;
	auto argument = [&](const char *column) {
		projected.push_back(ProjectColumn(get, function, column));
		return projected.size() - 1;
	};
	auto optional_argument = [&](const char *column) {
		return column ? optional_idx(argument(column)) : optional_idx();
	};
	filter->schema_oid = optional_argument(rule.schema_oid);
	for (auto column : rule.entry_oids) {
		filter->entry_oids.push_back(argument(column));
	}
	filter->internal = optional_argument(rule.internal);
	for (auto &names : rule.names) {
		NameColumns columns;
		columns.catalog = optional_argument(names.catalog);
		columns.schema = optional_argument(names.schema);
		columns.name = optional_argument(names.name);
		filter->names.push_back(columns);
	}
	std::function<unique_ptr<LogicalOperator>(unique_ptr<LogicalOperator>)> give_type_oids;
	if (type_oid.IsValid()) {
		give_type_oids = [&](unique_ptr<LogicalOperator> visible) {
			return TypeOids::GiveAgain(get, std::move(visible), scan_index, visible_columns, type_oid.GetIndex(),
			                           ProjectColumn(get, function, rule.internal),
			                           ProjectColumn(get, function, "logical_type"));
		};
	}
	FilterScan(get, slot, projected, "access_policies_visible", VisibleRows,
	           make_uniq<ListingFilterData>(std::move(filter)), give_type_oids);
}

} // namespace

void VisibilityRules::Check(ClientContext &context, Visibility &visibility, const string &function,
                            const vector<Value> &inputs) {
	auto &rule = FunctionRules::RuleFor(FunctionKind::TABLE, function).visible;
	auto what = StringUtil::Format("table function %s", function);
	switch (rule.kind) {
	case VisibleRuleKind::UNAFFECTED:
	case VisibleRuleKind::LISTING:
	case VisibleRuleKind::OWN_SETTING:
		return;
	case VisibleRuleKind::REFUSED:
		PolicyError::Refuse(what, rule.reason);
	case VisibleRuleKind::NAME_ARGUMENT:
		if (rule.argument < inputs.size()) {
			CheckNameArgument(context, visibility, inputs[rule.argument]);
		}
		return;
	case VisibleRuleKind::CATALOG_ARGUMENT:
		if (rule.argument < inputs.size()) {
			CheckCatalogArgument(context, visibility, rule, what, inputs[rule.argument]);
		}
		return;
	}
}

void VisibilityRules::CheckScalar(BindScalarFunctionInput &input) {
	auto name = input.GetBoundFunction().GetName().GetIdentifierName();
	if (FunctionRules::RuleFor(FunctionKind::SCALAR, name).visible.kind == VisibleRuleKind::OWN_SETTING) {
		OwnSetting::CheckCurrentSetting(input);
	}
}

void VisibilityRules::ProtectListing(Binder &binder, Visibility &visibility, unique_ptr<LogicalOperator> &slot) {
	auto &get = slot->Cast<LogicalGet>();
	auto function = get.function.GetName().GetIdentifierName();
	auto &rule = FunctionRules::RuleFor(FunctionKind::TABLE, function).visible;
	switch (rule.kind) {
	case VisibleRuleKind::LISTING:
		ProtectObjectListing(binder, visibility, get, rule.listing, slot);
		return;
	case VisibleRuleKind::OWN_SETTING: {
		auto name = ProjectColumn(get, function, "name");
		FilterScan(get, slot, {name}, "access_policies_visible_settings", VisibleSettings, nullptr);
		return;
	}
	default:
		return;
	}
}

} // namespace duckdb
