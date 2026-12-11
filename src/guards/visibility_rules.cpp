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
#include "duckdb/planner/expression/bound_constant_expression.hpp"
#include "hidden_lookups.hpp"
#include "hidden_names.hpp"
#include "own_setting.hpp"
#include "policy_errors.hpp"
#include "statement_names.hpp"
#include "type_oids.hpp"
#include "upstream_compat.hpp"
#include "type_strings.hpp"
#include "visibility.hpp"

namespace duckdb {

namespace {

//===--------------------------------------------------------------------===//
// Arguments
//===--------------------------------------------------------------------===//
//! A table name that the function looks up outside the binder (pragma_table_info, pragma_show): a hidden table fails
//! as a missing one
void CheckNameArgument(Visibility &visibility, const Value &argument) {
	if (argument.IsNull()) {
		return;
	}
	auto name = HiddenLookups::ParseName(argument.ToString());
	if (!name) {
		// the function raises its own error
		return;
	}
	auto hidden = HiddenLookups::FindEntry(visibility, *name, CatalogType::TABLE_ENTRY);
	if (hidden) {
		throw HiddenLookups::MissingEntry(visibility, CatalogType::TABLE_ENTRY, *name, *hidden);
	}
}

void CheckCatalogArgument(Visibility &visibility, const VisibleRule &rule, const string &what, const Value &argument) {
	if (argument.IsNull()) {
		return;
	}
	auto catalog = argument.ToString();
	if (!Catalog::GetCatalogEntry(visibility.GetContext(), Identifier(catalog))) {
		// the function raises its own error
		return;
	}
	if (!visibility.CatalogVisible(catalog)) {
		throw UpstreamCompat::MissingCatalog(rule.catalog_error, catalog);
	}
	if (rule.whole_catalog_reason && !visibility.CatalogFullyVisible(catalog)) {
		PolicyError::Refuse(what, rule.whole_catalog_reason);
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
	shared_ptr<const StatementVisible> visible;
	//! Oids of the visible schemas
	unordered_set<int64_t> visible_schemas;
	//! Keys of (catalog, schema name) that a hidden nested schema shares: without a schema oid, a row of a schema of
	//! such a name may be one of the hidden schema
	unordered_set<string> ambiguous_schemas;
	//! Keys of (catalog, schema name, entry name) of the entries of those hidden schemas
	unordered_set<string> ambiguous_entries;
	//! Oids of the visible entries, for listings that name entries by oid
	unordered_set<int64_t> visible_entries;

	//! The positions of the arguments of the filter
	optional_idx schema_oid;
	vector<idx_t> entry_oids;
	optional_idx internal;
	vector<NameColumns> names;
};

//! The oid column of duckdb_types(), in a scan that reads it
struct TypeOidColumn {
	//! The table index that the scan had, which the operators above read its columns by
	TableIndex scan_index;
	//! How many columns of the scan the operators above read: the first ones
	idx_t read_columns;
	//! The position of the oid column among them
	idx_t position;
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

	//! The answer for the last name asked about: the rows of a listing come grouped by catalog and schema
	struct LastAnswer {
		string catalog;
		string schema;
		bool listed = false;
		bool valid = false;

		bool Matches(const string &catalog_p, const string &schema_p) const {
			return valid && catalog == catalog_p && schema == schema_p;
		}
		bool Set(string catalog_p, string schema_p, bool listed_p) {
			catalog = std::move(catalog_p);
			schema = std::move(schema_p);
			listed = listed_p;
			valid = true;
			return listed;
		}
	};

	bool CatalogListed(const string &catalog) const {
		if (last_catalog.Matches(catalog, string())) {
			return last_catalog.listed;
		}
		return last_catalog.Set(catalog, string(), filter.visible->CatalogListed(catalog));
	}

	bool SchemaListed(const string &catalog, const string &schema) const {
		if (last_schema.Matches(catalog, schema)) {
			return last_schema.listed;
		}
		return last_schema.Set(catalog, schema, filter.visible->SchemaListed(catalog, schema));
	}

	//! Whether the object that the columns name in the row is visible
	bool KeepObject(const NameIterators &object, idx_t row, bool built_in) const {
		auto catalog = (*object.catalog)[row];
		if (!catalog.IsValid()) {
			return false;
		}
		auto catalog_name = catalog.GetValue().GetString();
		if (!CatalogListed(catalog_name)) {
			return false;
		}
		if (built_in || !object.schema || !(*object.schema)[row].IsValid()) {
			// a built-in entry, or a row without a schema
			return true;
		}
		auto schema_name = (*object.schema)[row].GetValue().GetString();
		bool ambiguous = !filter.schema_oid.IsValid() &&
		                 filter.ambiguous_schemas.count(QualifiedObjectName::Key({catalog_name, schema_name}));
		if (!object.name) {
			return !ambiguous && SchemaListed(catalog_name, schema_name);
		}
		auto name = (*object.name)[row];
		if (!name.IsValid()) {
			// a row without the object (a constraint without a referenced table)
			return !ambiguous;
		}
		auto entry_name = name.GetValue().GetString();
		if (ambiguous &&
		    filter.ambiguous_entries.count(QualifiedObjectName::Key({catalog_name, schema_name, entry_name}))) {
			// the hidden schema has an entry of that name: the row may be its own
			return false;
		}
		return filter.visible->EntryListed(catalog_name, schema_name, entry_name);
	}

	const ListingFilter &filter;
	unique_ptr<OidIterator> schema_oids;
	vector<unique_ptr<OidIterator>> entry_oids;
	unique_ptr<VectorIterator<bool>> internal;
	vector<NameIterators> names;
	mutable LastAnswer last_catalog;
	mutable LastAnswer last_schema;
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
		// the rule of the listing doesn't match this version of DuckDB: test/sql/k_visibility_listings.test fails too
		PolicyError::Refuse("table function " + function,
		                    StringUtil::Format("its column %s, which `visible` filters on, is missing", column_name));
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

//! The types of the entries that the listing without a schema oid names (duckdb_functions), as the sets that a schema
//! keeps them in
constexpr CatalogType LISTED_ENTRY_TYPES[] = {CatalogType::SCALAR_FUNCTION_ENTRY, CatalogType::TABLE_FUNCTION_ENTRY,
                                              CatalogType::PRAGMA_FUNCTION_ENTRY};

shared_ptr<ListingFilter> FreezeFilter(ClientContext &context, Visibility &visibility, const ListingRule &rule) {
	auto filter = make_shared_ptr<ListingFilter>();
	filter->visible = visibility.Freeze();
	if (rule.schema_oid || !rule.names.empty()) {
		for (auto &schema_ref : Catalog::GetAllSchemas(context)) {
			auto &schema = schema_ref.get();
			if (visibility.IsVisible(schema)) {
				filter->visible_schemas.insert(NumericCast<int64_t>(schema.oid));
			} else if (schema.GetParentSchema() && !rule.schema_oid) {
				auto catalog_name = schema.ParentCatalog().GetName().GetIdentifierName();
				auto schema_name = schema.name.GetIdentifierName();
				filter->ambiguous_schemas.insert(QualifiedObjectName::Key({catalog_name, schema_name}));
				for (auto type : LISTED_ENTRY_TYPES) {
					schema.Scan(context, type, [&](CatalogEntry &entry) {
						filter->ambiguous_entries.insert(
						    QualifiedObjectName::Key({catalog_name, schema_name, entry.name.GetIdentifierName()}));
					});
				}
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

//! The scan in `slot`, under a filter that keeps the rows for which `keep` (over the columns of the scan at
//! `positions`) is true
unique_ptr<LogicalOperator> FilterScan(LogicalGet &get, unique_ptr<LogicalOperator> slot,
                                       const vector<idx_t> &positions, const char *filter_name, scalar_function_t keep,
                                       unique_ptr<FunctionData> bind_data) {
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
	return std::move(filter);
}

//! Puts the visible rows of the scan of `function` in a secure view, so that no expression of the query runs on the
//! rows that the filter drops
void SecureView(unique_ptr<LogicalOperator> &slot, const string &function, unique_ptr<LogicalOperator> visible) {
	slot = make_uniq<LogicalSecureView>("access_policies: visible objects of " + function, std::move(visible));
}

//! Before the scan of duckdb_types() is filtered: when it reads the oids, the scan takes a new table index, for the
//! projection that gives the oids again to take the one it had (GiveTypeOids)
optional<TypeOidColumn> TakeTypeOids(Binder &binder, LogicalGet &get, const BuiltInTypeColumns &columns) {
	auto &column_ids = get.GetColumnIds();
	for (idx_t i = 0; i < column_ids.size(); i++) {
		if (column_ids[i].IsVirtualColumn() ||
		    get.names[column_ids[i].GetPrimaryIndex()].GetIdentifierName() != columns.oid) {
			continue;
		}
		TypeOidColumn column {get.table_index, column_ids.size(), i};
		get.table_index = binder.GenerateTableIndex();
		return column;
	}
	return optional<TypeOidColumn>();
}

//! Over the visible rows of the scan of duckdb_types(): gives the oids again
unique_ptr<LogicalOperator> GiveTypeOids(LogicalGet &get, const string &function, const BuiltInTypeColumns &columns,
                                         const TypeOidColumn &oids, unique_ptr<LogicalOperator> visible) {
	auto internal = ProjectColumn(get, function, columns.internal);
	auto logical_type = ProjectColumn(get, function, columns.logical_type);
	return TypeOids::GiveAgain(get, std::move(visible), oids.scan_index, oids.read_columns, oids.position, internal,
	                           logical_type);
}

void ProtectObjectListing(Binder &binder, Visibility &visibility, LogicalGet &get, const ListingRule &rule,
                          unique_ptr<LogicalOperator> &slot) {
	auto function = get.function.GetName().GetIdentifierName();
	auto filter = FreezeFilter(binder.context, visibility, rule);
	auto built_in_types = rule.built_in_types;
	auto type_oids = built_in_types ? TakeTypeOids(binder, get, *built_in_types) : optional<TypeOidColumn>();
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
	filter->internal = optional_argument(built_in_types ? built_in_types->internal : nullptr);
	for (auto &names : rule.names) {
		NameColumns columns;
		columns.catalog = optional_argument(names.catalog);
		columns.schema = optional_argument(names.schema);
		columns.name = optional_argument(names.name);
		filter->names.push_back(columns);
	}
	auto visible = FilterScan(get, std::move(slot), projected, "access_policies_visible", VisibleRows,
	                          make_uniq<ListingFilterData>(std::move(filter)));
	if (built_in_types && type_oids) {
		visible = GiveTypeOids(get, function, *built_in_types, *type_oids, std::move(visible));
	}
	SecureView(slot, function, std::move(visible));
}

} // namespace

namespace VisibilityRules {

void CheckArguments(Visibility &visibility, const VisibleRule &rule, const string &what, const vector<Value> &inputs) {
	if (!visibility.Restricts()) {
		return;
	}
	switch (rule.kind) {
	case VisibleRuleKind::UNAFFECTED:
	case VisibleRuleKind::LISTING:
	case VisibleRuleKind::OWN_SETTING:
	case VisibleRuleKind::TYPE_ARGUMENT:
	case VisibleRuleKind::SEQUENCE_ARGUMENT:
	case VisibleRuleKind::REFUSED:
		// nothing of a table function to look up (a refused one was refused already)
		return;
	case VisibleRuleKind::NAME_ARGUMENT:
		if (!inputs.empty()) {
			CheckNameArgument(visibility, inputs[0]);
		}
		return;
	case VisibleRuleKind::CATALOG_ARGUMENT:
		if (!inputs.empty()) {
			CheckCatalogArgument(visibility, rule, what, inputs[0]);
		}
		return;
	}
}

void ResolveArguments(Visibility &visibility, const VisibleRule &rule, vector<Value> &inputs) {
	if (!visibility.Restricts() || rule.kind != VisibleRuleKind::NAME_ARGUMENT || inputs.empty() ||
	    inputs[0].IsNull()) {
		return;
	}
	auto resolved = HiddenRenames::ResolveAmbiguous(visibility, inputs[0].ToString(), CatalogType::TABLE_ENTRY);
	if (resolved) {
		inputs[0] = Value(*resolved);
	}
}

namespace {

//! The first argument of a scalar function, when it is the constant string that the function reads a name from
optional<string> NameArgumentOf(BindScalarFunctionInput &input) {
	auto name = input.GetArguments().empty() ? optional<Value>() : input.TryGetConstant(0);
	if (!name || name->IsNull() || name->type() != LogicalType::VARCHAR) {
		// the function raises its own error
		return optional<string>();
	}
	return name->GetValue<string>();
}

//! The name of an entry of `type` in the first argument, with the one the session resolves it to written in its
//! place when DuckDB finds it ambiguous with a hidden catalog or schema
optional<string> ResolvedNameArgument(Visibility &visibility, BindScalarFunctionInput &input, CatalogType type) {
	auto name = NameArgumentOf(input);
	if (!name) {
		return name;
	}
	auto resolved = HiddenRenames::ResolveAmbiguous(visibility, *name, type);
	if (!resolved) {
		return name;
	}
	auto &argument = input.GetArguments()[0];
	auto alias = argument->GetAlias();
	argument = make_uniq<BoundConstantExpression>(Value(*resolved));
	argument->SetAlias(alias);
	return resolved;
}

//! nextval, currval and setval look the sequence `written` up with the binder that binds them, which isn't always the
//! one of the statement: the parameters of EXECUTE, the arguments of PRAGMA and the expressions of an index have
//! binders of their own, without the lookups that hide entries. Looked up the same way here, a sequence that is not
//! visible fails with DuckDB's error for the name with its hidden part missing, and a missing one without the
//! suggestions that may name hidden sequences (the errors of the arguments of PRAGMA are raised as they are)
void FailOnHiddenSequence(Visibility &visibility, Binder &binder, const string &written) {
	auto name = HiddenLookups::ParseName(written);
	if (!name) {
		// DuckDB raises its own error for a string that isn't a name
		return;
	}
	bool visible = false;
	auto error =
	    PolicyError::Catch([&]() { visible = visibility.IsVisible(UpstreamCompat::LookupSequence(binder, *name)); });
	if (visible) {
		return;
	}
	ErrorData missing_error(UpstreamCompat::MissingEntry(CatalogType::SEQUENCE_ENTRY, name->Name()));
	RenamedNames renamed;
	auto missing = *name;
	StatementName missing_name(CatalogType::SEQUENCE_ENTRY, missing);
	HiddenRenames::Rename(visibility, missing_name, renamed);
	if (!renamed.empty()) {
		// a name that no entry has always fails to look up: fail closed if it didn't
		auto lookup_error = PolicyError::Catch([&]() { UpstreamCompat::LookupSequence(binder, missing); });
		error = lookup_error.HasError() ? HiddenRenames::Restore(lookup_error, renamed) : missing_error;
	} else if (!error.HasError() || HiddenLookups::IsHiddenEntryError(error)) {
		// hidden where the binder looks it up, which isn't where the session does (a definition bound in its schema)
		error = missing_error;
	}
	auto without_suggestions = UpstreamCompat::WithoutSuggestions(error);
	(without_suggestions ? *without_suggestions : error).Throw();
}

} // namespace

void CheckScalar(Visibility &visibility, const VisibleRule &rule, BindScalarFunctionInput &input) {
	if (!visibility.Restricts()) {
		return;
	}
	switch (rule.kind) {
	case VisibleRuleKind::OWN_SETTING:
		OwnSetting::CheckCurrentSetting(input);
		return;
	case VisibleRuleKind::TYPE_ARGUMENT: {
		// as make_type() binds: the name of the type is its first argument, a constant string
		auto name = ResolvedNameArgument(visibility, input, CatalogType::TYPE_ENTRY);
		if (name) {
			TypeStrings::FailOnHiddenTypeName(visibility, *name);
		}
		return;
	}
	case VisibleRuleKind::SEQUENCE_ARGUMENT: {
		// as nextval() binds: the name of the sequence is its first argument, a constant string
		auto name = ResolvedNameArgument(visibility, input, CatalogType::SEQUENCE_ENTRY);
		if (name) {
			FailOnHiddenSequence(visibility, input.GetBinder(), *name);
		}
		return;
	}
	case VisibleRuleKind::UNAFFECTED:
	case VisibleRuleKind::LISTING:
	case VisibleRuleKind::NAME_ARGUMENT:
	case VisibleRuleKind::CATALOG_ARGUMENT:
	case VisibleRuleKind::REFUSED:
		// not rules of scalar functions (a refused one was refused already)
		return;
	}
}

void ProtectListing(Binder &binder, Visibility &visibility, const VisibleRule &rule,
                    unique_ptr<LogicalOperator> &slot) {
	if (!visibility.Restricts()) {
		return;
	}
	auto &get = slot->Cast<LogicalGet>();
	auto function = get.function.GetName().GetIdentifierName();
	switch (rule.kind) {
	case VisibleRuleKind::LISTING:
		ProtectObjectListing(binder, visibility, get, rule.listing, slot);
		return;
	case VisibleRuleKind::OWN_SETTING: {
		auto name = ProjectColumn(get, function, "name");
		auto visible =
		    FilterScan(get, std::move(slot), {name}, "access_policies_visible_settings", VisibleSettings, nullptr);
		SecureView(slot, function, std::move(visible));
		return;
	}
	case VisibleRuleKind::UNAFFECTED:
	case VisibleRuleKind::NAME_ARGUMENT:
	case VisibleRuleKind::CATALOG_ARGUMENT:
	case VisibleRuleKind::TYPE_ARGUMENT:
	case VisibleRuleKind::SEQUENCE_ARGUMENT:
	case VisibleRuleKind::REFUSED:
		// not listings
		return;
	}
}

} // namespace VisibilityRules

} // namespace duckdb
