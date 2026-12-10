#include "visibility_rules.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/dependency_manager.hpp"
#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/common/vector/flat_vector.hpp"
#include "duckdb/common/vector/vector_iterator.hpp"
#include "duckdb/function/scalar_function.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_function_expression.hpp"
#include "duckdb/planner/operator/logical_filter.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/common/enum_util.hpp"
#include "duckdb/execution/expression_executor_state.hpp"
#include "duckdb/planner/operator/logical_secure_view.hpp"
#include "policy_config.hpp"
#include "policy_errors.hpp"

namespace duckdb {

namespace {

//===--------------------------------------------------------------------===//
// Rules
//===--------------------------------------------------------------------===//
constexpr const char *CATALOGS_REASON = "it counts the attached databases, some of which are not visible";
constexpr const char *FILES_REASON = "it lists files that hold the data of objects, some of which are not visible";
constexpr const char *SECRETS_REASON =
    "it lists the scopes of secrets, which name the paths of data that is not visible";
constexpr const char *SNAPSHOTS_REASON = "it lists the names of changed objects, some of which are not visible";
constexpr const char *OPTIONS_REASON =
    "it lists the names of the schemas and tables that options are set for, some of which are not visible";

void DuckLakeMissingCatalog(const string &name) {
	throw BinderException("Failed to find attached database \"%s\"", name);
}

void MissingCatalog(const string &name) {
	throw BinderException("Catalog %s does not exist!", Identifier(name));
}

VisibilityRule Unaffected() {
	VisibilityRule rule;
	rule.kind = VisibilityRuleKind::UNAFFECTED;
	return rule;
}

VisibilityRule Listing(vector<ListingNames> names, const char *schema_oid = nullptr) {
	VisibilityRule rule;
	rule.kind = VisibilityRuleKind::LISTING;
	rule.names = std::move(names);
	rule.schema_oid = schema_oid;
	return rule;
}

VisibilityRule NameArgument(idx_t argument) {
	VisibilityRule rule;
	rule.kind = VisibilityRuleKind::NAME_ARGUMENT;
	rule.argument = argument;
	return rule;
}

VisibilityRule CatalogArgument(void (*missing_catalog)(const string &name)) {
	VisibilityRule rule;
	rule.kind = VisibilityRuleKind::CATALOG_ARGUMENT;
	rule.missing_catalog = missing_catalog;
	return rule;
}

VisibilityRule Refused(const char *reason) {
	VisibilityRule rule;
	rule.kind = VisibilityRuleKind::REFUSED;
	rule.reason = reason;
	return rule;
}

const case_insensitive_map_t<VisibilityRule> &Rules() {
	static const case_insensitive_map_t<VisibilityRule> rules = [] {
		case_insensitive_map_t<VisibilityRule> result;
		// catalog listings
		result["duckdb_databases"] = Listing({{"database_name", nullptr, nullptr}});
		result["pragma_database_size"] = Listing({{"database_name", nullptr, nullptr}});
		result["duckdb_schemas"] = Listing({{"database_name", "schema_name", nullptr}}, "oid");
		result["duckdb_tables"] = Listing({{"database_name", "schema_name", "table_name"}}, "schema_oid");
		result["duckdb_views"] = Listing({{"database_name", "schema_name", "view_name"}}, "schema_oid");
		result["duckdb_columns"] = Listing({{"database_name", "schema_name", "table_name"}}, "schema_oid");
		result["duckdb_indexes"] = Listing({{"database_name", "schema_name", "table_name"}}, "schema_oid");
		// a foreign key names the table it references, in the same schema
		result["duckdb_constraints"] = Listing(
		    {{"database_name", "schema_name", "table_name"}, {"database_name", "schema_name", "referenced_table"}},
		    "schema_oid");
		result["duckdb_sequences"] = Listing({{"database_name", "schema_name", "sequence_name"}}, "schema_oid");
		result["duckdb_triggers"] = Listing({{"database_name", "schema_name", "table_name"}}, "schema_oid");
		auto types = Listing({{"database_name", "schema_name", "type_name"}}, "schema_oid");
		types.internal = "internal";
		types.type_oid = "type_oid";
		result["duckdb_types"] = types;
		// it has no schema oid
		result["duckdb_functions"] = Listing({{"database_name", "schema_name", "function_name"}});
		auto dependencies = Listing({});
		dependencies.entry_oids = {"objid", "refobjid"};
		result["duckdb_dependencies"] = dependencies;
		// the settings: the policies are not readable
		auto settings = Listing({});
		settings.setting = "name";
		result["duckdb_settings"] = settings;
		// functions that look a table up by the name they are given
		result["pragma_table_info"] = NameArgument(0);
		result["pragma_show"] = NameArgument(0);
		// functions of a catalog
		result["pragma_metadata_info"] = CatalogArgument(MissingCatalog);
		for (auto name : {"ducklake_settings", "ducklake_current_snapshot", "ducklake_last_committed_snapshot",
		                  "ducklake_set_commit_message"}) {
			result[name] = CatalogArgument(DuckLakeMissingCatalog);
		}
		auto snapshots = CatalogArgument(DuckLakeMissingCatalog);
		snapshots.whole_catalog = true;
		snapshots.reason = SNAPSHOTS_REASON;
		result["ducklake_snapshots"] = snapshots;
		auto options = CatalogArgument(DuckLakeMissingCatalog);
		options.whole_catalog = true;
		options.reason = OPTIONS_REASON;
		result["ducklake_options"] = options;
		// functions that would tell about hidden objects
		result["duckdb_approx_database_count"] = Refused(CATALOGS_REASON);
		result["duckdb_external_file_cache"] = Refused(FILES_REASON);
		result["duckdb_temporary_files"] = Refused(FILES_REASON);
		result["duckdb_secrets"] = Refused(SECRETS_REASON);
		// functions that name no catalog object. query() and query_table() bind their SQL with the binder of the
		// connection, which hides what is not visible; pragmas run as SQL over the functions above, or name nothing
		for (auto name :
		     {// SQL, values computed from the arguments, files
		      "query", "query_table", "summary", "range", "generate_series", "unnest", "repeat", "repeat_row",
		      "json_each", "json_tree", "test_all_types", "test_vector_types", "icu_calendar_names",
		      "pg_timezone_names", "glob", "read_blob", "read_text", "read_csv", "read_csv_auto",
		      "read_single_csv_file", "sniff_csv", "read_json", "read_json_auto", "read_json_objects",
		      "read_json_objects_auto", "read_ndjson", "read_ndjson_auto", "read_ndjson_objects",
		      "read_single_json_file", "read_parquet", "parquet_scan", "read_single_parquet_file",
		      "parquet_bloom_probe", "parquet_file_metadata", "parquet_full_metadata", "parquet_kv_metadata",
		      "parquet_metadata", "parquet_page_index", "parquet_schema", "read_duckdb", "which_secret",
		      "enable_profiling",
		      // the rules of the extension, the settings and the state of the connection or of the database
		      "access_policies_function_rules", "access_policies_setting_rules", "duckdb_available_metrics",
		      "duckdb_connection_count", "duckdb_coordinate_systems", "duckdb_dialects", "duckdb_eviction_queues",
		      "duckdb_extension_repositories", "duckdb_extensions", "duckdb_external_resource_types",
		      "duckdb_external_resources", "duckdb_grammar_extensions", "duckdb_keywords", "duckdb_memory",
		      "duckdb_optimizers", "duckdb_prepared_statements", "duckdb_secret_type_parameters", "duckdb_secret_types",
		      "duckdb_variables", "pragma_collations", "pragma_platform", "pragma_user_agent", "pragma_version",
		      // pragmas
		      "collations", "database_list", "database_size", "disable_object_cache", "enable_object_cache",
		      "disable_optimizer", "enable_optimizer", "disable_print_progress_bar", "enable_print_progress_bar",
		      "disable_profile", "enable_profile", "disable_profiling", "disable_progress_bar", "enable_progress_bar",
		      "disable_verification", "enable_verification", "disable_verify_parallelism", "verify_parallelism",
		      "extension_versions", "functions", "metadata_info", "platform", "show", "show_databases", "show_tables",
		      "show_tables_expanded", "table_info", "user_agent", "version"}) {
			result[name] = Unaffected();
		}
		return result;
	}();
	return rules;
}

//===--------------------------------------------------------------------===//
// Listings
//===--------------------------------------------------------------------===//
//! What a listing scan keeps, frozen when it binds
struct ListingFilter {
	shared_ptr<const VisibleSet> visible;
	//! Oids of the visible schemas
	unordered_set<int64_t> visible_schemas;
	//! Keys of (catalog, schema name) that a hidden nested schema shares: without a schema oid, a row of a schema of
	//! such a name may be one of the hidden schema
	unordered_set<string> ambiguous_schemas;
	//! Oids of the visible entries, for listings that name entries by oid
	unordered_set<int64_t> visible_entries;

	//! The positions of the arguments of the filter: oid columns, then the internal column, then the name columns
	optional_idx schema_oid;
	vector<idx_t> entry_oids;
	optional_idx internal;
	vector<array<optional_idx, 3>> name_columns;
	optional_idx setting;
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

string Key(const vector<string> &parts) {
	return QualifiedObjectName::Key(parts);
}

using NameIterator = VectorIterator<string_t>;
using OidIterator = VectorIterator<int64_t>;

void VisibleRows(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &filter = *state.expr.Cast<BoundFunctionExpression>().BindInfo()->Cast<ListingFilterData>().filter;
	auto count = args.size();
	optional<OidIterator> schema_oids;
	if (filter.schema_oid.IsValid()) {
		schema_oids.emplace(args.data[filter.schema_oid.GetIndex()]);
	}
	vector<unique_ptr<OidIterator>> entry_oids;
	for (auto column : filter.entry_oids) {
		entry_oids.push_back(make_uniq<OidIterator>(args.data[column]));
	}
	optional<VectorIterator<bool>> internal;
	if (filter.internal.IsValid()) {
		internal.emplace(args.data[filter.internal.GetIndex()]);
	}
	vector<array<unique_ptr<NameIterator>, 3>> names(filter.name_columns.size());
	for (idx_t group = 0; group < filter.name_columns.size(); group++) {
		for (idx_t part = 0; part < 3; part++) {
			auto column = filter.name_columns[group][part];
			if (column.IsValid()) {
				names[group][part] = make_uniq<NameIterator>(args.data[column.GetIndex()]);
			}
		}
	}

	optional<NameIterator> settings;
	if (filter.setting.IsValid()) {
		settings.emplace(args.data[filter.setting.GetIndex()]);
	}

	auto writer = FlatVector::Writer<bool>(result, count);
	for (idx_t row = 0; row < count; row++) {
		bool keep = true;
		if (settings) {
			auto setting = (*settings)[row];
			keep = !setting.IsValid() || !StringUtil::CIEquals(setting.GetValue().GetString(), ACCESS_POLICIES_SETTING);
		}
		for (auto &oids : entry_oids) {
			auto oid = (*oids)[row];
			keep = keep && oid.IsValid() && filter.visible_entries.count(oid.GetValue());
		}
		bool built_in = internal && (*internal)[row].IsValid() && (*internal)[row].GetValue();
		if (keep && schema_oids && !built_in) {
			auto oid = (*schema_oids)[row];
			keep = oid.IsValid() && filter.visible_schemas.count(oid.GetValue());
		}
		for (idx_t group = 0; keep && group < names.size(); group++) {
			auto &columns = names[group];
			auto catalog = (*columns[0])[row];
			if (!catalog.IsValid()) {
				keep = false;
				break;
			}
			auto catalog_name = catalog.GetValue().GetString();
			if (!filter.visible->CatalogVisible(catalog_name)) {
				keep = false;
				break;
			}
			if (built_in || !columns[1] || !(*columns[1])[row].IsValid()) {
				continue;
			}
			auto schema_name = (*columns[1])[row].GetValue().GetString();
			if (!filter.schema_oid.IsValid() && filter.ambiguous_schemas.count(Key({catalog_name, schema_name}))) {
				keep = false;
				break;
			}
			if (!columns[2]) {
				keep = filter.visible->SchemaVisible(catalog_name, schema_name);
				continue;
			}
			auto name = (*columns[2])[row];
			if (name.IsValid()) {
				keep = filter.visible->EntryVisible(catalog_name, schema_name, name.GetValue().GetString());
			}
		}
		writer.WriteValue(keep);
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

shared_ptr<ListingFilter> FreezeFilter(ClientContext &context, Visibility &visibility, const VisibilityRule &rule) {
	auto filter = make_shared_ptr<ListingFilter>();
	filter->visible = visibility.Freeze();
	if (rule.schema_oid || !rule.names.empty()) {
		for (auto &schema_ref : Catalog::GetAllSchemas(context)) {
			auto &schema = schema_ref.get();
			if (visibility.IsVisible(schema)) {
				filter->visible_schemas.insert(NumericCast<int64_t>(schema.oid));
			} else if (schema.GetParentSchema()) {
				filter->ambiguous_schemas.insert(
				    Key({schema.ParentCatalog().GetName().GetIdentifierName(), schema.name.GetIdentifierName()}));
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

//! The oids that have been given, over the rows of one scan
struct TypeOidState : public FunctionLocalState {
	unordered_set<int64_t> given;
};

unique_ptr<FunctionLocalState> InitTypeOids(ExpressionState &, const BoundFunctionExpression &, FunctionData *) {
	return make_uniq<TypeOidState>();
}

//! duckdb_types() gives the oid of a built-in type to its first row over all the catalogs, so the oids of the visible
//! rows are given again as the function gives them, over the visible rows only: (type_oid, internal, logical_type)
void TypeOids(DataChunk &args, ExpressionState &state, Vector &result) {
	auto &given = ExecuteFunctionState::GetFunctionState(state)->Cast<TypeOidState>().given;
	UnifiedVectorFormat oids, internal, logical_types;
	args.data[0].ToUnifiedFormat(oids);
	args.data[1].ToUnifiedFormat(internal);
	args.data[2].ToUnifiedFormat(logical_types);
	auto oid_data = UnifiedVectorFormat::GetData<int64_t>(oids);
	auto internal_data = UnifiedVectorFormat::GetData<bool>(internal);
	auto logical_type_data = UnifiedVectorFormat::GetData<string_t>(logical_types);
	result.SetVectorType(VectorType::FLAT_VECTOR);
	auto result_data = FlatVector::GetDataMutable<int64_t>(result);
	auto &validity = FlatVector::ValidityMutable(result);
	for (idx_t row = 0; row < args.size(); row++) {
		auto oid_index = oids.sel->get_index(row);
		auto internal_index = internal.sel->get_index(row);
		auto logical_type_index = logical_types.sel->get_index(row);
		optional<int64_t> oid;
		if (internal.validity.RowIsValid(internal_index) && internal_data[internal_index] &&
		    logical_types.validity.RowIsValid(logical_type_index)) {
			oid = NumericCast<int64_t>(
			    EnumUtil::FromString<LogicalTypeId>(logical_type_data[logical_type_index].GetString()));
		} else if (oids.validity.RowIsValid(oid_index)) {
			oid = oid_data[oid_index];
		}
		if (!oid || !given.insert(*oid).second) {
			validity.SetInvalid(row);
			continue;
		}
		result_data[row] = *oid;
	}
}

//! The projection above the filter of a scan of duckdb_types() that gives the oids again. It takes the table index
//! that the scan had, so that the operators above still find their columns: the scan has a new one
unique_ptr<LogicalOperator> GiveTypeOids(LogicalGet &get, unique_ptr<LogicalOperator> filter, TableIndex scan_index,
                                         idx_t visible_columns, idx_t oid_position, idx_t internal_position,
                                         idx_t logical_type_position) {
	get.ResolveOperatorTypes();
	filter->ResolveOperatorTypes();
	auto bindings = get.GetColumnBindings();
	auto column = [&](idx_t position) {
		return make_uniq<BoundColumnRefExpression>(get.types[position], bindings[position]);
	};
	vector<unique_ptr<Expression>> expressions;
	for (idx_t i = 0; i < visible_columns; i++) {
		if (i != oid_position) {
			expressions.push_back(column(i));
			continue;
		}
		vector<unique_ptr<Expression>> arguments;
		arguments.push_back(column(i));
		arguments.push_back(column(internal_position));
		arguments.push_back(column(logical_type_position));
		ScalarFunction type_oids("access_policies_type_oid",
		                         {LogicalType::BIGINT, LogicalType::BOOLEAN, LogicalType::VARCHAR}, LogicalType::BIGINT,
		                         TypeOids);
		type_oids.SetInitStateCallback(InitTypeOids);
		type_oids.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
		type_oids.SetStability(FunctionStability::VOLATILE);
		expressions.push_back(
		    make_uniq<BoundFunctionExpression>(BoundScalarFunction(type_oids), std::move(arguments), nullptr));
	}
	auto projection = make_uniq<LogicalProjection>(scan_index, std::move(expressions));
	projection->children.push_back(std::move(filter));
	projection->ResolveOperatorTypes();
	return std::move(projection);
}

} // namespace

optional_ptr<const VisibilityRule> VisibilityRules::RuleFor(const string &function) {
	auto entry = Rules().find(function);
	if (entry == Rules().end()) {
		return nullptr;
	}
	return &entry->second;
}

const char *VisibilityRules::KindName(VisibilityRuleKind kind) {
	switch (kind) {
	case VisibilityRuleKind::UNAFFECTED:
		return "unaffected";
	case VisibilityRuleKind::LISTING:
		return "listing";
	case VisibilityRuleKind::NAME_ARGUMENT:
		return "name argument";
	case VisibilityRuleKind::CATALOG_ARGUMENT:
		return "catalog argument";
	case VisibilityRuleKind::REFUSED:
		return "refused";
	}
	return "unknown";
}

void VisibilityRules::Check(ClientContext &context, Visibility &visibility, const string &function,
                            const vector<Value> &inputs) {
	auto rule = RuleFor(function);
	auto what = StringUtil::Format("table function %s", function);
	if (!rule) {
		PolicyError::Refuse(what, "it is not known how \"visible\" applies to it");
	}
	switch (rule->kind) {
	case VisibilityRuleKind::UNAFFECTED:
	case VisibilityRuleKind::LISTING:
		return;
	case VisibilityRuleKind::REFUSED:
		PolicyError::Refuse(what, rule->reason);
	case VisibilityRuleKind::NAME_ARGUMENT:
		if (rule->argument < inputs.size()) {
			VisibilityLookups::CheckNameArgument(context, visibility, inputs[rule->argument]);
		}
		return;
	case VisibilityRuleKind::CATALOG_ARGUMENT: {
		if (rule->argument >= inputs.size() || inputs[rule->argument].IsNull()) {
			return;
		}
		auto catalog = inputs[rule->argument].ToString();
		if (!Catalog::GetCatalogEntry(context, Identifier(catalog))) {
			// the function raises its own error
			return;
		}
		if (!visibility.CatalogVisible(catalog)) {
			rule->missing_catalog(catalog);
		}
		if (rule->whole_catalog && !visibility.CatalogFullyVisible(catalog)) {
			PolicyError::Refuse(what, rule->reason);
		}
		return;
	}
	}
}

bool VisibilityRules::ProtectListing(Binder &binder, Visibility &visibility, unique_ptr<LogicalOperator> &slot) {
	auto &get = slot->Cast<LogicalGet>();
	auto function = get.function.GetName().GetIdentifierName();
	auto rule = RuleFor(function);
	if (!rule || rule->kind != VisibilityRuleKind::LISTING) {
		return false;
	}
	auto filter = FreezeFilter(binder.context, visibility, *rule);
	// the columns that the operators above read
	auto visible_columns = get.GetColumnIds().size();
	optional_idx type_oid;
	for (idx_t i = 0; rule->type_oid && i < visible_columns; i++) {
		auto &column_id = get.GetColumnIds()[i];
		if (!column_id.IsVirtualColumn() &&
		    get.names[column_id.GetPrimaryIndex()].GetIdentifierName() == rule->type_oid) {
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
	if (rule->schema_oid) {
		filter->schema_oid = argument(rule->schema_oid);
	}
	for (auto column : rule->entry_oids) {
		filter->entry_oids.push_back(argument(column));
	}
	if (rule->internal) {
		filter->internal = argument(rule->internal);
	}
	for (auto &names : rule->names) {
		array<optional_idx, 3> columns;
		idx_t part = 0;
		for (auto column : {names.catalog, names.schema, names.name}) {
			if (column) {
				columns[part] = argument(column);
			}
			part++;
		}
		filter->name_columns.push_back(columns);
	}
	if (rule->setting) {
		filter->setting = argument(rule->setting);
	}

	get.ResolveOperatorTypes();
	auto bindings = get.GetColumnBindings();
	vector<unique_ptr<Expression>> arguments;
	vector<LogicalType> argument_types;
	for (auto position : projected) {
		arguments.push_back(make_uniq<BoundColumnRefExpression>(get.types[position], bindings[position]));
		argument_types.push_back(get.types[position]);
	}
	ScalarFunction visible_rows("access_policies_visible", argument_types, LogicalType::BOOLEAN, VisibleRows);
	visible_rows.SetNullHandling(FunctionNullHandling::SPECIAL_HANDLING);
	auto condition = make_uniq<BoundFunctionExpression>(BoundScalarFunction(visible_rows), std::move(arguments),
	                                                    make_uniq<ListingFilterData>(std::move(filter)));
	auto scan_filter = make_uniq<LogicalFilter>(std::move(condition));
	scan_filter->children.push_back(std::move(slot));
	scan_filter->ResolveOperatorTypes();
	unique_ptr<LogicalOperator> visible = std::move(scan_filter);
	if (type_oid.IsValid()) {
		visible =
		    GiveTypeOids(get, std::move(visible), scan_index, visible_columns, type_oid.GetIndex(),
		                 ProjectColumn(get, function, rule->internal), ProjectColumn(get, function, "logical_type"));
	}
	slot = make_uniq<LogicalSecureView>("access_policies: visible objects of " + function, std::move(visible));
	return true;
}

const vector<string> &VisibilityRules::CheckedScalarFunctions() {
	static const vector<string> functions {"current_setting"};
	return functions;
}

void VisibilityRules::CheckScalar(BindScalarFunctionInput &input) {
	// as current_setting() binds: its argument is a constant name
	auto name = input.GetNonNullConstant(0).GetValue<Identifier>();
	if (StringUtil::CIEquals(name.GetIdentifierName(), ACCESS_POLICIES_SETTING)) {
		throw Catalog::UnrecognizedConfigurationError(input.GetClientContext(), name);
	}
}

} // namespace duckdb
