#include "scan_protection.hpp"

#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/parser/expression/conjunction_expression.hpp"
#include "duckdb/parser/expression/star_expression.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/bound_ref_wrapper.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_secure_view.hpp"
#include "duckdb/planner/tableref/bound_at_clause.hpp"
#include "enforcement_context.hpp"
#include "function_guard.hpp"
#include "mask_binder.hpp"
#include "plan_walker.hpp"
#include "policy_sql.hpp"
#include "statement_guard.hpp"

namespace duckdb {

ScanProtection::ScanProtection(EnforcementContext &enforcement_p, Binder &binder_p)
    : enforcement(enforcement_p), binder(binder_p) {
}

vector<TableScan> ScanProtection::AddScans(const vector<reference<unique_ptr<LogicalOperator>>> &scans) {
	vector<TableScan> result;
	for (auto &scan : scans) {
		auto &get = scan.get()->Cast<LogicalGet>();
		auto table = get.GetTable();
		if (!table) {
			FunctionGuard::CheckCall(enforcement, get.function.GetName().GetIdentifierName(), get.parameters,
			                         get.named_parameters);
			continue;
		}
		StatementGuard::CheckNotMetadata(enforcement.context, *table,
		                                 "reading table " + table->name.GetIdentifierName());
		optional<TableVersion> version;
		if (get.at_clause) {
			version = TableVersion {get.at_clause->Unit().GetIdentifierName(), get.at_clause->GetValue()};
		}
		result.push_back({scan, enforcement.resolver.Add(*table, std::move(version))});
	}
	return result;
}

void ScanProtection::Protect(const vector<TableScan> &scans) {
	for (auto &table_scan : scans) {
		ProtectScan(table_scan.scan.get(), enforcement.resolver.Get(table_scan.table));
	}
}

static string FilterNames(const ResolvedTable &table) {
	vector<string> names;
	for (auto &filter : table.row_filters) {
		names.push_back(filter.get().name);
	}
	return DisplayNames(names);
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
unique_ptr<LogicalOperator> ScanProtection::ApplyRowFilters(unique_ptr<LogicalOperator> scan,
                                                            const ResolvedTable &table) {
	auto &context = enforcement.context;
	auto &get = scan->Cast<LogicalGet>();
	auto entry = get.GetTable();
	if (!entry) {
		throw InternalException("access_policies: row filters on a scan without a table");
	}
	if (std::find(filtering.begin(), filtering.end(), table.name) != filtering.end()) {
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

		auto input_binder = Binder::CreateBinder(context, &binder, BinderType::VIEW_BINDER);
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

		auto filter_binder = Binder::CreateBinder(context, &binder, BinderType::VIEW_BINDER);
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
	vector<reference<unique_ptr<LogicalOperator>>> scans;
	for (auto &scan_ref : walker.scans) {
		if (scan_ref.get().get() != &original_get) {
			scans.push_back(scan_ref);
		}
	}
	filtering.push_back(table.name);
	Protect(AddScans(scans));
	filtering.pop_back();
	return result;
}

void ScanProtection::ProtectScan(unique_ptr<LogicalOperator> &scan, const ResolvedTable &table) {
	auto &get = scan->Cast<LogicalGet>();
	auto &column_ids = get.GetColumnIds();
	// per column of the scan: the mask that applies to it
	vector<optional_ptr<const MaskPolicy>> masks(column_ids.size());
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
	if (column_ids.empty()) {
		// a scan that reads no column (count(*)) still emits rows, which the projection has to carry
		get.AddColumnId(get.GetAnyColumn());
		masks.emplace_back();
	}
	get.ResolveOperatorTypes();
	auto types = get.types;
	auto original_index = get.table_index;
	get.table_index = binder.GenerateTableIndex();
	auto bindings = get.GetColumnBindings();
	D_ASSERT(bindings.size() == types.size());
	auto column_count = bindings.size();

	unique_ptr<LogicalOperator> source = std::move(scan);
	vector<string> applied;
	if (!table.row_filters.empty()) {
		source = ApplyRowFilters(std::move(source), table);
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
			auto &column_name = table.column_names[column_ids[i].GetPrimaryIndex()];
			expressions.push_back(
			    BindMask(enforcement.context, binder, *masks[i], value, table.name + "." + column_name));
			masked.push_back(StringUtil::Format("%s on %s", DisplayNames({masks[i]->name}), column_name));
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
	scan = make_uniq<LogicalSecureView>(label, std::move(projection));
}

} // namespace duckdb
