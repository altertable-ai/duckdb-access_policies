#include "policy_enforcement.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/attached_database.hpp"
#include "duckdb/main/client_context.hpp"
#include "duckdb/main/database_manager.hpp"
#include "duckdb/parser/expression/conjunction_expression.hpp"
#include "duckdb/parser/expression/constant_expression.hpp"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/expression/star_expression.hpp"
#include "duckdb/parser/parsed_data/copy_info.hpp"
#include "duckdb/parser/parsed_data/create_info.hpp"
#include "duckdb/parser/parsed_data/drop_info.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/parser.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/bound_ref_wrapper.hpp"
#include "duckdb/parser/statement/copy_statement.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/statement/explain_statement.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "duckdb/planner/expression/bound_subquery_expression.hpp"
#include "duckdb/planner/expression_binder.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/planner/operator/logical_alter.hpp"
#include "duckdb/planner/operator/logical_copy_to_file.hpp"
#include "duckdb/planner/operator/logical_create.hpp"
#include "duckdb/planner/operator/logical_create_index.hpp"
#include "duckdb/planner/operator/logical_create_table.hpp"
#include "duckdb/planner/operator/logical_delete.hpp"
#include "duckdb/planner/operator/logical_drop.hpp"
#include "duckdb/planner/operator/logical_explain.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_insert.hpp"
#include "duckdb/planner/operator/logical_merge_into.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_secure_view.hpp"
#include "duckdb/planner/operator/logical_update.hpp"
#include "duckdb/planner/parsed_data/bound_create_table_info.hpp"
#include "duckdb/planner/tableref/bound_at_clause.hpp"
#include "ducklake_metadata.hpp"
#include "function_guard.hpp"
#include "path_guard.hpp"
#include "policy_functions.hpp"
#include "policy_sql.hpp"
#include "session_state.hpp"

namespace duckdb {

static shared_ptr<const AccessPolicies> ActivePolicies(ClientContext &context) {
	auto state = AccessPoliciesState::Get(context);
	if (!state) {
		return nullptr;
	}
	return state->GetActivePolicies();
}

static string Quote(const string &name) {
	return "\"" + name + "\"";
}

static string QuoteList(const vector<string> &names) {
	vector<string> quoted;
	for (auto &name : names) {
		quoted.push_back(Quote(name));
	}
	return StringUtil::Join(quoted, ", ");
}

static void Refuse(const string &what, const string &reason) {
	throw PermissionException("access_policies: %s is refused while policies are set: %s", what, reason);
}

//===--------------------------------------------------------------------===//
// Resolving the policies of tables
//===--------------------------------------------------------------------===//
struct TableTarget {
	explicit TableTarget(TableCatalogEntry &table_p) : table(table_p) {
	}
	TableCatalogEntry &table;
	string at_unit;
	Value at_value;

	string Key() const {
		return std::to_string(reinterpret_cast<uintptr_t>(&table)) + "\x1f" + at_unit + "\x1f" +
		       (at_value.IsNull() ? string() : at_value.ToString());
	}
};

struct ResolvedTable {
	string name;
	//! Per column (logical index): the mask that applies to it, if any
	vector<optional_ptr<const Policy>> column_masks;
	vector<string> column_names;
	vector<reference<const Policy>> row_filters;

	bool Matched() const {
		if (!row_filters.empty()) {
			return true;
		}
		for (auto &mask : column_masks) {
			if (mask) {
				return true;
			}
		}
		return false;
	}
	vector<string> PolicyNames() const {
		vector<string> result;
		for (auto &mask : column_masks) {
			if (mask && std::find(result.begin(), result.end(), mask->name) == result.end()) {
				result.push_back(mask->name);
			}
		}
		for (auto &filter : row_filters) {
			result.push_back(filter.get().name);
		}
		return result;
	}
};

static string TableName(TableCatalogEntry &table) {
	return table.ParentCatalog().GetName().GetIdentifierName() + "." + table.ParentSchema().name.GetIdentifierName() +
	       "." + table.name.GetIdentifierName();
}

static bool HasTag(const vector<DuckLakeTag> &tags, const TagSelector &selector) {
	for (auto &tag : tags) {
		if (tag.key == selector.name && (!selector.has_value || (tag.has_value && tag.value == selector.value))) {
			return true;
		}
	}
	return false;
}

//! Whether any policy could match a table of this catalog - if not, its metadata need not be read
static bool CouldMatchCatalog(const AccessPolicies &policies, const string &catalog) {
	for (auto list : {&policies.masks, &policies.row_filters}) {
		for (auto &policy : *list) {
			if (policy.has_tag) {
				return true;
			}
			for (auto &object : policy.objects) {
				if (!object.parts.empty() && StringUtil::CIEquals(object.parts[0], catalog)) {
					return true;
				}
			}
		}
	}
	return false;
}

class PolicyResolver {
public:
	PolicyResolver(ClientContext &context_p, const AccessPolicies &policies_p)
	    : context(context_p), policies(policies_p) {
	}

	void Add(const TableTarget &target) {
		if (resolved.count(target.Key())) {
			return;
		}
		pending.push_back(target);
		resolved[target.Key()] = nullptr;
	}

	//! Resolves every table that was added
	void Resolve() {
		// read the metadata of each DuckLake catalog once
		vector<pair<reference<AttachedDatabase>, vector<idx_t>>> ducklake_targets;
		unordered_map<AttachedDatabase *, idx_t> target_of_database;
		for (idx_t i = 0; i < pending.size(); i++) {
			auto &catalog = pending[i].table.ParentCatalog();
			if (!DuckLakeMetadata::IsDuckLake(catalog) ||
			    !CouldMatchCatalog(policies, catalog.GetName().GetIdentifierName())) {
				continue;
			}
			auto &database = catalog.GetAttached();
			auto existing = target_of_database.find(&database);
			if (existing == target_of_database.end()) {
				target_of_database[&database] = ducklake_targets.size();
				ducklake_targets.emplace_back(database, vector<idx_t> {i});
			} else {
				ducklake_targets[existing->second].second.push_back(i);
			}
		}
		vector<DuckLakeTableTags> ducklake_tags(pending.size());
		vector<bool> is_ducklake(pending.size(), false);
		for (auto &entry : ducklake_targets) {
			vector<DuckLakeTableRequest> requests;
			for (auto i : entry.second) {
				auto &target = pending[i];
				DuckLakeTableRequest request;
				request.schema = target.table.ParentSchema().name.GetIdentifierName();
				request.table = target.table.name.GetIdentifierName();
				request.at_unit = target.at_unit;
				request.at_value = target.at_value;
				requests.push_back(std::move(request));
			}
			auto tags = DuckLakeMetadata::ReadTags(context, entry.first.get(), requests);
			for (idx_t r = 0; r < requests.size(); r++) {
				auto i = entry.second[r];
				is_ducklake[i] = true;
				ducklake_tags[i] = std::move(tags[requests[r].Key()]);
			}
		}
		for (idx_t i = 0; i < pending.size(); i++) {
			auto result =
			    make_uniq<ResolvedTable>(ResolveTable(pending[i], is_ducklake[i] ? &ducklake_tags[i] : nullptr));
			resolved[pending[i].Key()] = std::move(result);
		}
		pending.clear();
	}

	const ResolvedTable &Get(const TableTarget &target) {
		auto entry = resolved.find(target.Key());
		if (entry == resolved.end() || !entry->second) {
			throw InternalException("access_policies: table %s was not resolved", TableName(target.table));
		}
		return *entry->second;
	}

private:
	ResolvedTable ResolveTable(const TableTarget &target, optional_ptr<DuckLakeTableTags> tags) {
		auto &table = target.table;
		ResolvedTable result;
		result.name = TableName(table);
		auto catalog_name = table.ParentCatalog().GetName().GetIdentifierName();
		auto schema_name = table.ParentSchema().name.GetIdentifierName();
		auto table_name = table.name.GetIdentifierName();
		if (tags) {
			if (!tags->found) {
				throw PermissionException("access_policies: cannot find table %s in the metadata of its DuckLake "
				                          "catalog, so its policies cannot be checked (tables created in an open "
				                          "transaction can be used once it commits)",
				                          result.name);
			}
			if (tags->latest_table.empty()) {
				throw PermissionException("access_policies: table %s no longer exists at the latest snapshot of its "
				                          "DuckLake catalog, so its policies cannot be checked",
				                          result.name);
			}
			// names in policies refer to the latest snapshot: the table may have been renamed since
			schema_name = tags->latest_schema;
			table_name = tags->latest_table;
		}
		static const vector<DuckLakeTag> no_tags;
		auto &columns = table.GetColumns();
		for (auto &column : columns.Logical()) {
			auto column_name = column.Name().GetIdentifierName();
			auto latest_column_name = column_name;
			auto column_tags = &no_tags;
			if (tags) {
				auto id = tags->column_ids.find(column_name);
				if (id == tags->column_ids.end()) {
					throw PermissionException("access_policies: cannot find column %s of table %s in the metadata of "
					                          "its DuckLake catalog, so its policies cannot be checked",
					                          column_name, result.name);
				}
				auto latest = tags->latest_column_names.find(id->second);
				if (latest == tags->latest_column_names.end()) {
					throw PermissionException("access_policies: column %s of table %s no longer exists at the latest "
					                          "snapshot of its DuckLake catalog, so its policies cannot be checked",
					                          column_name, result.name);
				}
				latest_column_name = latest->second;
				auto column_tag_entry = tags->column_tags.find(id->second);
				if (column_tag_entry != tags->column_tags.end()) {
					column_tags = &column_tag_entry->second;
				}
			}
			vector<reference<const Policy>> matches;
			for (auto &mask : policies.masks) {
				bool match = false;
				if (mask.has_tag) {
					match = HasTag(*column_tags, mask.tag);
				} else {
					for (auto &object : mask.objects) {
						if (object.MatchesColumn(catalog_name, schema_name, table_name, latest_column_name)) {
							match = true;
							break;
						}
					}
				}
				if (match) {
					matches.push_back(mask);
				}
			}
			auto display = result.name + "." + column_name;
			if (matches.size() > 1) {
				throw PermissionException("access_policies: column %s is matched by more than one mask (%s), so the "
				                          "query is refused",
				                          display, QuoteList({matches[0].get().name, matches[1].get().name}));
			}
			if (!matches.empty() && column.Generated()) {
				throw NotImplementedException("access_policies: mask \"%s\" matches generated column %s, which "
				                              "cannot be masked",
				                              matches[0].get().name, display);
			}
			result.column_masks.push_back(matches.empty() ? nullptr : &matches[0].get());
			result.column_names.push_back(column_name);
		}
		for (auto &filter : policies.row_filters) {
			bool match = false;
			if (filter.has_tag) {
				match = tags && HasTag(tags->table_tags, filter.tag);
			} else {
				for (auto &object : filter.objects) {
					if (object.MatchesTable(catalog_name, schema_name, table_name)) {
						match = true;
						break;
					}
				}
			}
			if (match) {
				result.row_filters.push_back(filter);
			}
		}
		return result;
	}

private:
	ClientContext &context;
	const AccessPolicies &policies;
	vector<TableTarget> pending;
	unordered_map<string, unique_ptr<ResolvedTable>> resolved;
};

//===--------------------------------------------------------------------===//
// Masks
//===--------------------------------------------------------------------===//
static constexpr const char *VALUE_NAME = "val";

static unique_ptr<Expression> BindMask(ClientContext &context, Binder &parent_binder, const Policy &policy,
                                       const LogicalType &type, const BoundColumnRefExpression &value,
                                       const string &column) {
	auto &sql = policy.MaskFor(type);
	unique_ptr<Expression> result;
	auto dummy_index = parent_binder.GenerateTableIndex();
	try {
		auto expression = PolicySQL::Parse(context, sql);
		PolicySQL::PrepareMask(*expression, policy.name);
		auto binder = Binder::CreateBinder(context);
		vector<Identifier> names {Identifier(VALUE_NAME)};
		vector<LogicalType> types {type};
		binder->bind_context.AddGenericBinding(dummy_index, Identifier("access_policies_mask_input"), names, types);
		ExpressionBinder expression_binder(*binder, context);
		result = expression_binder.Bind(expression);
	} catch (std::exception &ex) {
		ErrorData error(ex);
		throw BinderException("access_policies: cannot apply mask \"%s\" to column %s (%s): %s", policy.name, column,
		                      type.ToString(), error.RawMessage());
	}
	bool foreign_reference = false;
	ExpressionIterator::EnumerateExpression(result, [&](unique_ptr<Expression> &child) {
		if (child->GetExpressionClass() != ExpressionClass::BOUND_COLUMN_REF) {
			return;
		}
		auto &column_ref = child->Cast<BoundColumnRefExpression>();
		if (column_ref.Binding().table_index != dummy_index || column_ref.Depth() != 0) {
			foreign_reference = true;
			return;
		}
		child = value.Copy();
	});
	if (foreign_reference) {
		throw BinderException("access_policies: mask \"%s\" can only refer to %s", policy.name, VALUE_NAME);
	}
	return CastMaskResult(context, std::move(result), type, policy.name, column);
}

//===--------------------------------------------------------------------===//
// Walking the plan
//===--------------------------------------------------------------------===//
struct PlanWalker {
	vector<reference<unique_ptr<LogicalOperator>>> gets;
	vector<reference<LogicalOperator>> operators;

	void Walk(unique_ptr<LogicalOperator> &op) {
		operators.push_back(*op);
		LogicalOperatorVisitor::EnumerateExpressions(*op,
		                                             [&](unique_ptr<Expression> *child) { WalkExpression(*child); });
		for (auto &child : op->children) {
			Walk(child);
		}
		if (op->type == LogicalOperatorType::LOGICAL_GET) {
			gets.push_back(op);
		}
	}

	void WalkExpression(unique_ptr<Expression> &expr) {
		ExpressionIterator::EnumerateExpression(expr, [&](Expression &child) {
			if (child.GetExpressionClass() == ExpressionClass::BOUND_SUBQUERY) {
				auto &subquery = child.Cast<BoundSubqueryExpression>();
				auto &bound = subquery.SubqueryMutable();
				if (bound.plan) {
					Walk(bound.plan);
				}
			}
		});
	}
};

static void CheckNotMetadata(ClientContext &context, const string &catalog, const string &what) {
	if (!catalog.empty() && DuckLakeMetadata::IsMetadataCatalog(context, catalog)) {
		throw PermissionException("access_policies: %s is refused while policies are set: \"%s\" is the metadata "
		                          "catalog of a DuckLake catalog",
		                          what, catalog);
	}
}

static void CheckTableNotMetadata(ClientContext &context, TableCatalogEntry &table, const string &what) {
	CheckNotMetadata(context, table.ParentCatalog().GetName().GetIdentifierName(), what);
}

static void RefuseProtected(const ResolvedTable &table, const string &what) {
	if (!table.Matched()) {
		return;
	}
	throw PermissionException("access_policies: %s on table %s is refused: the table is protected by %s", what,
	                          table.name, QuoteList(table.PolicyNames()));
}

//! The table an ALTER, DROP or CREATE OR REPLACE refers to, if it is a table that exists
static optional_ptr<TableCatalogEntry> LookupTable(ClientContext &context, const QualifiedName &name_p) {
	try {
		// "a.b" may name a schema or a catalog, as the binder decides
		auto name = name_p;
		Binder::BindSchemaOrCatalog(context, name);
		return Catalog::GetEntry<TableCatalogEntry>(context, name, OnEntryNotFound::RETURN_NULL);
	} catch (CatalogException &) {
		// the name refers to an entry of another type
		return nullptr;
	}
}

//! The catalog a possibly unqualified name refers to
static string CatalogOf(ClientContext &context, const QualifiedName &name_p) {
	auto name = name_p;
	Binder::BindSchemaOrCatalog(context, name);
	return name.Catalog().GetIdentifierName();
}

//===--------------------------------------------------------------------===//
// Protecting reads
//===--------------------------------------------------------------------===//
struct ProtectionState {
	ProtectionState(ClientContext &context_p, Binder &binder_p, const AccessPolicies &policies_p)
	    : context(context_p), binder(binder_p), policies(policies_p) {
	}

	ClientContext &context;
	Binder &binder;
	const AccessPolicies &policies;
	//! The tables whose row filters are being applied, to refuse a row filter that reads its own table
	vector<string> filtering;
};

static void ProtectReads(ProtectionState &state, PolicyResolver &resolver,
                         const vector<reference<unique_ptr<LogicalOperator>>> &gets);

static string FilterNames(const ResolvedTable &table) {
	vector<string> names;
	for (auto &filter : table.row_filters) {
		names.push_back(filter.get().name);
	}
	return QuoteList(names);
}

//! Adds every column of the table to the scan, so that row filters can use any of them, and returns the names of
//! the columns of the scan
static vector<Identifier> ScanAllColumns(LogicalGet &get, TableCatalogEntry &table) {
	unordered_set<column_t> present;
	for (auto &column_id : get.GetColumnIds()) {
		present.insert(column_id.GetPrimaryIndex());
	}
	for (auto &column : table.GetColumns().Logical()) {
		if (column.Generated()) {
			continue;
		}
		auto index = column.Logical().index;
		if (!present.count(index)) {
			get.AddColumnId(index);
			present.insert(index);
		}
	}
	vector<Identifier> names;
	auto &column_ids = get.GetColumnIds();
	for (idx_t i = 0; i < column_ids.size(); i++) {
		auto index = column_ids[i].GetPrimaryIndex();
		if (column_ids[i].IsVirtualColumn() || index >= table.GetColumns().LogicalColumnCount()) {
			names.emplace_back("__access_policies_column_" + std::to_string(i));
		} else {
			names.push_back(table.GetColumns().GetColumn(LogicalIndex(index)).GetName());
		}
	}
	return names;
}

//! Puts the row filters of the table on top of its scan: SELECT * FROM <scan> WHERE <filter> AND ..., bound by a
//! binder that sees neither the CTEs nor the columns of the query
static unique_ptr<LogicalOperator> ApplyRowFilters(ProtectionState &state, unique_ptr<LogicalOperator> scan,
                                                   const ResolvedTable &table) {
	auto &context = state.context;
	auto &get = scan->Cast<LogicalGet>();
	auto entry = get.GetTable();
	if (!entry) {
		throw InternalException("access_policies: row filters on a scan without a table");
	}
	if (std::find(state.filtering.begin(), state.filtering.end(), table.name) != state.filtering.end()) {
		throw PermissionException("access_policies: row filter %s of table %s reads the table itself, so the query "
		                          "is refused",
		                          FilterNames(table), table.name);
	}
	if (!get.projection_ids.empty()) {
		throw NotImplementedException("access_policies: cannot apply row filter %s to table %s: the scan projects "
		                              "its columns",
		                              FilterNames(table), table.name);
	}
	auto names = ScanAllColumns(get, *entry);
	get.ResolveOperatorTypes();
	auto types = get.types;
	auto &original_get = get;

	unique_ptr<LogicalOperator> result;
	try {
		unique_ptr<ParsedExpression> condition;
		for (auto &filter_ref : table.row_filters) {
			auto &filter = filter_ref.get();
			auto expression = PolicySQL::Parse(context, filter.filter);
			PolicySQL::PrepareFilter(*expression, filter.name);
			condition = condition ? make_uniq<ConjunctionExpression>(ExpressionType::CONJUNCTION_AND,
			                                                         std::move(condition), std::move(expression))
			                      : std::move(expression);
		}

		auto input_binder = Binder::CreateBinder(context, &state.binder, BinderType::VIEW_BINDER);
		input_binder->bind_context.AddGenericBinding(get.table_index, entry->name, names, types);
		BoundStatement input;
		input.plan = std::move(scan);
		input.names = names;
		input.types = types;

		auto node = make_uniq<SelectNode>();
		node->select_list.push_back(make_uniq<StarExpression>());
		node->from_table = make_uniq<BoundRefWrapper>(std::move(input), std::move(input_binder));
		node->where_clause = std::move(condition);
		SelectStatement select;
		select.node = std::move(node);

		auto filter_binder = Binder::CreateBinder(context, &state.binder, BinderType::VIEW_BINDER);
		auto bound = filter_binder->Bind(select.Cast<SQLStatement>());
		result = std::move(bound.plan);
	} catch (std::exception &ex) {
		ErrorData error(ex);
		if (error.Type() == ExceptionType::PERMISSION || error.Type() == ExceptionType::INTERRUPT) {
			throw;
		}
		throw BinderException("access_policies: cannot apply row filter %s to table %s: %s", FilterNames(table),
		                      table.name, error.RawMessage());
	}

	// the tables that the filters read get their own policies
	PlanWalker walker;
	walker.Walk(result);
	vector<reference<unique_ptr<LogicalOperator>>> gets;
	for (auto &get_ref : walker.gets) {
		if (get_ref.get().get() != &original_get) {
			gets.push_back(get_ref);
		}
	}
	if (!gets.empty()) {
		state.filtering.push_back(table.name);
		PolicyResolver resolver(context, state.policies);
		ProtectReads(state, resolver, gets);
		state.filtering.pop_back();
	}
	return result;
}

static void ProtectGet(ProtectionState &state, unique_ptr<LogicalOperator> &op_ref, const ResolvedTable &table) {
	auto &context = state.context;
	auto &get = op_ref->Cast<LogicalGet>();
	auto &column_ids = get.GetColumnIds();
	vector<optional_ptr<const Policy>> masks(column_ids.size());
	bool any_mask = false;
	for (idx_t i = 0; i < column_ids.size(); i++) {
		auto &column = column_ids[i];
		if (column.IsVirtualColumn()) {
			continue;
		}
		auto index = column.GetPrimaryIndex();
		if (index >= table.column_masks.size() || !table.column_masks[index]) {
			continue;
		}
		if (column.HasChildren()) {
			throw NotImplementedException("access_policies: cannot apply mask \"%s\" to a part of column %s.%s",
			                              table.column_masks[index]->name, table.name, table.column_names[index]);
		}
		masks[i] = table.column_masks[index];
		any_mask = true;
	}
	if (!any_mask && table.row_filters.empty()) {
		return;
	}
	if (get.GetColumnIds().empty()) {
		// a scan that reads no column (count(*)) still emits rows, which the projection has to carry
		get.AddColumnId(get.GetAnyColumn());
		masks.emplace_back();
	}
	get.ResolveOperatorTypes();
	auto types = get.types;
	auto original_index = get.table_index;
	get.table_index = state.binder.GenerateTableIndex();
	auto bindings = get.GetColumnBindings();
	D_ASSERT(bindings.size() == types.size());
	auto column_count = bindings.size();

	unique_ptr<LogicalOperator> source = std::move(op_ref);
	vector<string> applied;
	if (!table.row_filters.empty()) {
		source = ApplyRowFilters(state, std::move(source), table);
		source->ResolveOperatorTypes();
		auto filtered = source->GetColumnBindings();
		if (filtered.size() < column_count) {
			throw InternalException("access_policies: the row filters of table %s lost columns", table.name);
		}
		bindings.assign(filtered.begin(), filtered.begin() + static_cast<int64_t>(column_count));
		applied.push_back("row filters: " + FilterNames(table));
	}

	vector<unique_ptr<Expression>> expressions;
	vector<string> masked;
	for (idx_t i = 0; i < column_count; i++) {
		BoundColumnRefExpression value(types[i], bindings[i]);
		if (masks[i]) {
			auto index = column_ids[i].GetPrimaryIndex();
			auto column = table.name + "." + table.column_names[index];
			expressions.push_back(BindMask(context, state.binder, *masks[i], types[i], value, column));
			masked.push_back(StringUtil::Format("%s on %s", Quote(masks[i]->name), table.column_names[index]));
		} else {
			expressions.push_back(value.Copy());
		}
	}
	if (!masked.empty()) {
		applied.push_back("masks: " + StringUtil::Join(masked, ", "));
	}
	auto projection = make_uniq<LogicalProjection>(original_index, std::move(expressions));
	projection->children.push_back(std::move(source));
	auto label = StringUtil::Format("access_policies: %s (%s)", table.name, StringUtil::Join(applied, "; "));
	op_ref = make_uniq<LogicalSecureView>(label, std::move(projection));
}

//! Checks the scans of table functions, and applies the policies to the scans of tables
static void ProtectReads(ProtectionState &state, PolicyResolver &resolver,
                         const vector<reference<unique_ptr<LogicalOperator>>> &gets) {
	auto &context = state.context;
	vector<unique_ptr<TableTarget>> targets;
	for (auto &get_ref : gets) {
		auto &get = get_ref.get()->Cast<LogicalGet>();
		auto table = get.GetTable();
		if (!table) {
			auto name = get.function.GetName().GetIdentifierName();
			FunctionGuard::CheckCall(context, name, get.parameters, get.named_parameters);
			targets.push_back(nullptr);
			continue;
		}
		CheckTableNotMetadata(context, *table, "reading table " + table->name.GetIdentifierName());
		TableTarget target(*table);
		if (get.at_clause) {
			target.at_unit = get.at_clause->Unit().GetIdentifierName();
			target.at_value = get.at_clause->GetValue();
		}
		resolver.Add(target);
		targets.push_back(make_uniq<TableTarget>(target));
	}
	resolver.Resolve();
	for (idx_t i = 0; i < gets.size(); i++) {
		if (targets[i]) {
			ProtectGet(state, gets[i].get(), resolver.Get(*targets[i]));
		}
	}
}

//===--------------------------------------------------------------------===//
// Before binding
//===--------------------------------------------------------------------===//
static void CheckCopyPath(ClientContext &context, CopyInfo &info) {
	string path = info.file_path;
	if (info.file_path_expression) {
		if (info.file_path_expression->GetExpressionClass() != ExpressionClass::CONSTANT) {
			Refuse("COPY with a computed file name", "the file name must be a literal so that it can be checked");
		}
		path = info.file_path_expression->Cast<ConstantExpression>().GetLiteral().ToValue().ToString();
	}
	auto closed = PathGuard::GetClosedPaths(context);
	PathGuard::Check(context, closed, path, info.is_from ? "COPY FROM" : "COPY TO");
}

static void PreBindStatement(ClientContext &context, const AccessPolicies &policies, SQLStatement &statement) {
	switch (statement.type) {
	case StatementType::ATTACH_STATEMENT:
	case StatementType::DETACH_STATEMENT:
		Refuse(StatementTypeToString(statement.type), "attaching and detaching databases could change what the "
		                                              "policies apply to");
	case StatementType::LOAD_STATEMENT:
	case StatementType::UPDATE_EXTENSIONS_STATEMENT:
		Refuse(StatementTypeToString(statement.type), "extensions could replace the code that enforces the policies");
	case StatementType::EXPORT_STATEMENT:
	case StatementType::COPY_DATABASE_STATEMENT:
		Refuse(StatementTypeToString(statement.type), "it copies whole databases, which bypasses the policies");
	case StatementType::VACUUM_STATEMENT:
	case StatementType::ANALYZE_STATEMENT:
		Refuse(StatementTypeToString(statement.type), "it computes statistics over the values of columns");
	case StatementType::EXTENSION_STATEMENT:
	case StatementType::CONNECT_STATEMENT:
	case StatementType::DISCONNECT_STATEMENT:
	case StatementType::EXTERNAL_RESOURCE_STATEMENT:
	case StatementType::PASSTHROUGH_STATEMENT:
		Refuse(StatementTypeToString(statement.type), "the policies cannot be checked against it");
	case StatementType::CREATE_STATEMENT: {
		auto &create = statement.Cast<CreateStatement>();
		if (create.info->type == CatalogType::TRIGGER_ENTRY) {
			Refuse("CREATE TRIGGER", "a trigger runs its statements in the connections of other users");
		}
		break;
	}
	case StatementType::COPY_STATEMENT: {
		auto &info = *statement.Cast<CopyStatement>().info;
		if (info.is_from) {
			// the source file is read while COPY binds, so the target is checked first
			auto table = LookupTable(context, info.GetQualifiedName());
			if (table) {
				CheckTableNotMetadata(context, *table, "COPY FROM");
				PolicyResolver resolver(context, policies);
				TableTarget target(*table);
				resolver.Add(target);
				resolver.Resolve();
				RefuseProtected(resolver.Get(target), "COPY FROM");
			}
		}
		CheckCopyPath(context, info);
		break;
	}
	case StatementType::EXPLAIN_STATEMENT:
		PreBindStatement(context, policies, *statement.Cast<ExplainStatement>().stmt);
		break;
	default:
		break;
	}
}

void PolicyEnforcement::PreBind(PlannerExtensionInput &input, SQLStatement &statement) {
	auto policies = ActivePolicies(input.context);
	if (!policies) {
		return;
	}
	PreBindStatement(input.context, *policies, statement);
}

struct DeferredCheck {
	TableTarget target;
	string what;
};

void PolicyEnforcement::PostBind(PlannerExtensionInput &input, BoundStatement &statement) {
	auto &context = input.context;
	auto policies = ActivePolicies(context);
	if (!policies || !statement.plan) {
		return;
	}
	auto &root = statement.plan;
	if (root->type == LogicalOperatorType::LOGICAL_PREPARE || root->type == LogicalOperatorType::LOGICAL_EXECUTE) {
		// the prepared statement is planned (and checked) on its own
		return;
	}
	PlanWalker walker;
	walker.Walk(root);

	PolicyResolver resolver(context, *policies);
	vector<DeferredCheck> checks;
	auto check_table = [&](TableCatalogEntry &table, const string &what) {
		CheckTableNotMetadata(context, table, what);
		TableTarget target(table);
		resolver.Add(target);
		checks.push_back({target, what});
	};
	auto check_name = [&](const QualifiedName &name, const string &what) {
		CheckNotMetadata(context, CatalogOf(context, name), what);
		auto table = LookupTable(context, name);
		if (table) {
			check_table(*table, what);
		}
	};

	for (auto &op_ref : walker.operators) {
		auto &op = op_ref.get();
		switch (op.type) {
		case LogicalOperatorType::LOGICAL_INSERT:
			check_table(op.Cast<LogicalInsert>().table, "INSERT");
			break;
		case LogicalOperatorType::LOGICAL_UPDATE:
			check_table(op.Cast<LogicalUpdate>().table, "UPDATE");
			break;
		case LogicalOperatorType::LOGICAL_DELETE:
			check_table(op.Cast<LogicalDelete>().table, "DELETE");
			break;
		case LogicalOperatorType::LOGICAL_MERGE_INTO:
			check_table(op.Cast<LogicalMergeInto>().table, "MERGE INTO");
			break;
		case LogicalOperatorType::LOGICAL_CREATE_INDEX:
			check_table(op.Cast<LogicalCreateIndex>().table, "CREATE INDEX");
			break;
		case LogicalOperatorType::LOGICAL_CREATE_TABLE: {
			auto &info = *op.Cast<LogicalCreateTable>().info->base;
			auto qualified =
			    QualifiedName(op.Cast<LogicalCreateTable>().info->schema.ParentCatalog().GetName(),
			                  op.Cast<LogicalCreateTable>().info->schema.name, info.GetQualifiedName().Name());
			CheckNotMetadata(context, qualified.Catalog().GetIdentifierName(), "CREATE TABLE");
			if (info.on_conflict == OnCreateConflict::REPLACE_ON_CONFLICT) {
				check_name(qualified, "CREATE OR REPLACE TABLE");
			}
			break;
		}
		case LogicalOperatorType::LOGICAL_CREATE_VIEW:
		case LogicalOperatorType::LOGICAL_CREATE_SEQUENCE:
		case LogicalOperatorType::LOGICAL_CREATE_SCHEMA:
		case LogicalOperatorType::LOGICAL_CREATE_MACRO:
		case LogicalOperatorType::LOGICAL_CREATE_TYPE: {
			auto &create = op.Cast<LogicalCreate>();
			auto catalog = create.schema ? create.schema->ParentCatalog().GetName().GetIdentifierName()
			                             : create.info->GetQualifiedName().Catalog().GetIdentifierName();
			CheckNotMetadata(context, catalog, "CREATE");
			break;
		}
		case LogicalOperatorType::LOGICAL_CREATE_TRIGGER:
			Refuse("CREATE TRIGGER", "a trigger runs its statements in the connections of other users");
		case LogicalOperatorType::LOGICAL_ALTER: {
			auto &info = *op.Cast<LogicalAlter>().info;
			if (info.type == AlterType::ALTER_DATABASE) {
				Refuse("ALTER DATABASE", "renaming databases could change what the policies apply to");
			}
			check_name(info.GetQualifiedName(), "ALTER");
			break;
		}
		case LogicalOperatorType::LOGICAL_DROP: {
			auto &info = *op.Cast<LogicalDrop>().info;
			auto &name = info.GetQualifiedName();
			switch (info.type) {
			case CatalogType::DATABASE_ENTRY:
				Refuse("DROP DATABASE", "detaching databases could change what the policies apply to");
			case CatalogType::SCHEMA_ENTRY: {
				// a schema can only be dropped with the tables in it when CASCADE is given
				auto catalog = name.Catalog().GetIdentifierName();
				if (catalog.empty()) {
					catalog = name.Schema().GetIdentifierName();
				}
				if (catalog.empty()) {
					catalog = DatabaseManager::GetDefaultDatabase(context).GetIdentifierName();
				}
				CheckNotMetadata(context, catalog, "DROP SCHEMA");
				if (!info.cascade) {
					break;
				}
				auto schema =
				    Catalog::GetSchema(context, Identifier(catalog), name.Name(), OnEntryNotFound::RETURN_NULL);
				if (!schema) {
					if (info.if_not_found == OnEntryNotFound::RETURN_NULL) {
						break;
					}
					Refuse("DROP SCHEMA ... CASCADE",
					       "the schema cannot be found, so the tables in it cannot be checked");
				}
				schema->Scan(context, CatalogType::TABLE_ENTRY, [&](CatalogEntry &entry) {
					check_table(entry.Cast<TableCatalogEntry>(), "DROP SCHEMA ... CASCADE");
				});
				break;
			}
			default:
				check_name(name, "DROP");
				break;
			}
			break;
		}
		case LogicalOperatorType::LOGICAL_COPY_TO_FILE: {
			auto &copy = op.Cast<LogicalCopyToFile>();
			auto closed = PathGuard::GetClosedPaths(context);
			PathGuard::Check(context, closed, copy.file_path, "COPY TO");
			break;
		}
		case LogicalOperatorType::LOGICAL_ATTACH:
		case LogicalOperatorType::LOGICAL_DETACH:
		case LogicalOperatorType::LOGICAL_LOAD:
		case LogicalOperatorType::LOGICAL_UPDATE_EXTENSIONS:
		case LogicalOperatorType::LOGICAL_EXPORT:
		case LogicalOperatorType::LOGICAL_COPY_DATABASE:
		case LogicalOperatorType::LOGICAL_VACUUM:
		case LogicalOperatorType::LOGICAL_CONNECT:
		case LogicalOperatorType::LOGICAL_DISCONNECT:
		case LogicalOperatorType::LOGICAL_EXTERNAL_RESOURCE:
		case LogicalOperatorType::LOGICAL_EXTENSION_OPERATOR:
			Refuse(LogicalOperatorToString(op.type), "the policies cannot be checked against it");
		default:
			break;
		}
	}

	// refusals are decided on the policies of the tables before any read is rewritten
	resolver.Resolve();
	for (auto &check : checks) {
		RefuseProtected(resolver.Get(check.target), check.what);
	}
	ProtectionState state(context, input.binder, *policies);
	ProtectReads(state, resolver, walker.gets);

	if (root->type == LogicalOperatorType::LOGICAL_EXPLAIN) {
		auto &explain = root->Cast<LogicalExplain>();
		if (!explain.logical_plan_unopt.empty()) {
			explain.logical_plan_unopt = explain.children[0]->ToString(context, explain.format);
		}
	}
}

} // namespace duckdb
