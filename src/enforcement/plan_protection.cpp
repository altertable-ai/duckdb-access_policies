#include "plan_protection.hpp"

#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/parser/expression/columnref_expression.hpp"
#include "duckdb/parser/expression/conjunction_expression.hpp"
#include "duckdb/parser/query_node/select_node.hpp"
#include "duckdb/parser/statement/select_statement.hpp"
#include "duckdb/parser/tableref/bound_ref_wrapper.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/expression/bound_subquery_expression.hpp"
#include "duckdb/planner/expression_iterator.hpp"
#include "duckdb/planner/logical_operator_visitor.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_secure_view.hpp"
#include "duckdb/planner/tableref/bound_at_clause.hpp"
#include "enforcement_context.hpp"
#include "function_rules.hpp"
#include "mask_binder.hpp"
#include "policy_errors.hpp"
#include "policy_sql.hpp"

namespace duckdb {

namespace {

//! Lists the operators of a plan, including those of subqueries in expressions
struct PlanWalker {
	vector<reference<LogicalOperator>> operators;
	//! The scans, as the slots that hold them, so that they can be replaced
	vector<reference<unique_ptr<LogicalOperator>>> scans;

	void Walk(unique_ptr<LogicalOperator> &op) {
		operators.push_back(*op);
		LogicalOperatorVisitor::EnumerateExpressions(*op,
		                                             [&](unique_ptr<Expression> *child) { WalkExpression(*child); });
		for (auto &child : op->children) {
			Walk(child);
		}
		if (op->type == LogicalOperatorType::LOGICAL_GET) {
			scans.push_back(op);
		}
	}

	void WalkExpression(unique_ptr<Expression> &expr) {
		ExpressionIterator::EnumerateExpression(expr, [&](Expression &child) {
			if (child.GetExpressionClass() != ExpressionClass::BOUND_SUBQUERY) {
				return;
			}
			auto &subquery = child.Cast<BoundSubqueryExpression>().SubqueryMutable();
			if (subquery.plan) {
				Walk(subquery.plan);
			}
		});
	}
};

string FilterNames(const ResolvedTable &table) {
	vector<string> names;
	for (auto &filter : table.row_filters) {
		names.push_back(filter.get().name);
	}
	return PolicyError::Names(names);
}

//! The mask that applies to a column of a scan, if any
optional_ptr<const MaskPolicy> MaskOf(const ColumnIndex &column, const ResolvedTable &table) {
	if (column.IsVirtualColumn()) {
		return nullptr;
	}
	auto index = column.GetPrimaryIndex();
	if (index >= table.column_masks.size() || !table.column_masks[index]) {
		return nullptr;
	}
	if (column.HasChildren()) {
		throw NotImplementedException(PolicyError::Format("cannot apply mask \"%s\" to a part of column %s.%s",
		                                                  table.column_masks[index]->name, table.name,
		                                                  table.column_names[index]));
	}
	return table.column_masks[index];
}

//! The name a row filter knows a column of a scan by
Identifier ColumnName(const ColumnIndex &column, idx_t position, TableCatalogEntry &table) {
	auto index = column.GetPrimaryIndex();
	if (column.IsVirtualColumn() || index >= table.GetColumns().LogicalColumnCount()) {
		return Identifier("__access_policies_column_" + std::to_string(position));
	}
	return table.GetColumns().GetColumn(LogicalIndex(index)).GetName();
}

//! Adds every column of the table to the scan, after the columns it reads, so that row filters can use any of them
void ScanAllColumns(LogicalGet &get, TableCatalogEntry &table) {
	unordered_set<column_t> present;
	for (auto &column_id : get.GetColumnIds()) {
		present.insert(column_id.GetPrimaryIndex());
	}
	for (auto &column : table.GetColumns().Logical()) {
		auto index = column.Logical().index;
		if (!column.Generated() && present.insert(index).second) {
			get.AddColumnId(index);
		}
	}
}

//! The conjunction of the row filters of the table
unique_ptr<ParsedExpression> FilterCondition(const ResolvedTable &table) {
	unique_ptr<ParsedExpression> condition;
	for (auto &filter : table.row_filters) {
		auto expression = filter.get().filter.expression->Copy();
		condition = condition ? make_uniq<ConjunctionExpression>(ExpressionType::CONJUNCTION_AND, std::move(condition),
		                                                         std::move(expression))
		                      : std::move(expression);
	}
	return condition;
}

} // namespace

//! A column of a protected scan
struct PlanProtection::ScanColumn {
	Identifier name;
	LogicalType type;
	//! Where the column comes from: the scan, then the row filters
	ColumnBinding binding;
	optional_ptr<const MaskPolicy> mask;
};

PlanProtection::PlanProtection(EnforcementContext &enforcement_p, Binder &binder_p)
    : enforcement(enforcement_p), binder(binder_p) {
}

void PlanProtection::Enforce(unique_ptr<LogicalOperator> &plan) {
	// one level at a time: the scans of the statement, then those of the plans their row filters bind, and so on. The
	// tables of a level are resolved together, on the first Get
	vector<PendingScan> level;
	Collect(plan, nullptr, {}, level);
	while (true) {
		for (auto &write : writes) {
			StatementGuard::CheckWrite(enforcement, write);
		}
		writes.clear();
		if (level.empty()) {
			return;
		}
		vector<PendingScan> next_level;
		for (auto &scan : level) {
			ProtectScan(scan, next_level);
		}
		level = std::move(next_level);
	}
}

void PlanProtection::Collect(unique_ptr<LogicalOperator> &plan, optional_ptr<LogicalOperator> skip,
                             const vector<string> &filtered_by, vector<PendingScan> &level) {
	PlanWalker walker;
	walker.Walk(plan);
	for (auto &op : walker.operators) {
		StatementGuard::CheckOperator(enforcement, op, writes);
	}
	for (auto &slot : walker.scans) {
		auto &get = slot.get()->Cast<LogicalGet>();
		if (&get == skip.get()) {
			continue;
		}
		auto table = get.GetTable();
		if (!table) {
			FunctionRules::Check(FunctionKind::TABLE, enforcement.paths, get.function.GetName().GetIdentifierName(),
			                     get.parameters, get.named_parameters);
			continue;
		}
		StatementGuard::CheckNotMetadata(enforcement.context, *table,
		                                 "reading table " + table->name.GetIdentifierName());
		optional<TableVersion> version;
		if (get.at_clause) {
			auto table_name = StringUtil::Join(vector<string> {table->ParentCatalog().GetName().GetIdentifierName(),
			                                                   table->ParentSchema().name.GetIdentifierName(),
			                                                   table->name.GetIdentifierName()},
			                                   ".");
			version = TableVersion::Parse(get.at_clause->Unit().GetIdentifierName(), get.at_clause->GetValue(),
			                              table_name);
		}
		auto handle = enforcement.resolver.Add(*table, std::move(version));
		level.push_back(PendingScan {slot, *table, handle, filtered_by});
	}
}

void PlanProtection::ProtectScan(const PendingScan &pending, vector<PendingScan> &next_level) {
	auto &table = enforcement.resolver.Get(pending.handle);
	auto &slot = pending.slot.get();
	auto &get = slot->Cast<LogicalGet>();
	bool any_mask = false;
	for (auto &column : get.GetColumnIds()) {
		any_mask = MaskOf(column, table) || any_mask;
	}
	if (!any_mask && table.row_filters.empty()) {
		return;
	}
	auto read_count = get.GetColumnIds().size();
	if (read_count == 0) {
		// a scan that reads no column (count(*)) still emits rows, which the projection has to carry
		get.AddColumnId(get.GetAnyColumn());
	}
	get.ResolveOperatorTypes();
	auto original_index = get.table_index;
	get.table_index = binder.GenerateTableIndex();
	auto bindings = get.GetColumnBindings();
	auto &column_ids = get.GetColumnIds();
	D_ASSERT(bindings.size() == column_ids.size() && get.types.size() == column_ids.size());
	vector<ScanColumn> columns;
	for (idx_t i = 0; i < column_ids.size(); i++) {
		auto mask = i < read_count ? MaskOf(column_ids[i], table) : nullptr;
		columns.push_back(ScanColumn {ColumnName(column_ids[i], i, pending.table), get.types[i], bindings[i], mask});
	}

	unique_ptr<LogicalOperator> source = std::move(slot);
	vector<string> applied;
	if (!table.row_filters.empty()) {
		source = ApplyRowFilters(std::move(source), pending, table, columns, next_level);
		applied.push_back("row filters: " + FilterNames(table));
	}

	vector<unique_ptr<Expression>> expressions;
	vector<string> masked;
	for (auto &column : columns) {
		BoundColumnRefExpression value(column.type, column.binding);
		if (!column.mask) {
			expressions.push_back(value.Copy());
			continue;
		}
		auto column_name = column.name.GetIdentifierName();
		expressions.push_back(
		    BindMask(enforcement.context, binder, *column.mask, value, table.name + "." + column_name));
		masked.push_back(StringUtil::Format("%s on %s", PolicyError::Names({column.mask->name}), column_name));
	}
	if (!masked.empty()) {
		applied.push_back("masks: " + StringUtil::Join(masked, ", "));
	}
	auto projection = make_uniq<LogicalProjection>(original_index, std::move(expressions));
	projection->children.push_back(std::move(source));
	auto label = StringUtil::Format("access_policies: %s (%s)", table.name, StringUtil::Join(applied, "; "));
	slot = make_uniq<LogicalSecureView>(label, std::move(projection));
}

unique_ptr<LogicalOperator> PlanProtection::ApplyRowFilters(unique_ptr<LogicalOperator> scan,
                                                            const PendingScan &pending, const ResolvedTable &table,
                                                            vector<ScanColumn> &columns,
                                                            vector<PendingScan> &next_level) {
	auto &filtered_by = pending.filtered_by;
	if (std::find(filtered_by.begin(), filtered_by.end(), table.name) != filtered_by.end()) {
		throw PermissionException(PolicyError::Format("row filter %s of table %s reads the table itself, directly or "
		                                              "through other row filters, so the query is refused",
		                                              FilterNames(table), table.name));
	}
	auto &get = scan->Cast<LogicalGet>();
	if (!get.projection_ids.empty()) {
		// the optimizer sets projection ids, and runs after this: refuse a scan that has them rather than misread it
		throw NotImplementedException(PolicyError::Format("cannot apply row filter %s to table %s: the scan projects "
		                                                  "its columns",
		                                                  FilterNames(table), table.name));
	}
	auto &entry = pending.table.get();
	ScanAllColumns(get, entry);
	get.ResolveOperatorTypes();
	vector<Identifier> names;
	auto &column_ids = get.GetColumnIds();
	for (idx_t i = 0; i < column_ids.size(); i++) {
		names.push_back(ColumnName(column_ids[i], i, entry));
	}

	// SELECT <the columns of the scan> FROM <scan> WHERE <filter> AND ..., bound by a binder that sees neither the
	// CTEs nor the columns of the query
	auto &original_get = get;
	unique_ptr<LogicalOperator> result;
	try {
		auto input_binder = Binder::CreateBinder(enforcement.context, &binder, BinderType::VIEW_BINDER);
		input_binder->bind_context.AddGenericBinding(get.table_index, entry.name, names, get.types);
		BoundStatement input;
		input.names = names;
		input.types = get.types;
		input.plan = std::move(scan);

		auto node = make_uniq<SelectNode>();
		for (auto &column : columns) {
			node->select_list.push_back(make_uniq<ColumnRefExpression>(column.name, entry.name));
		}
		node->from_table = make_uniq<BoundRefWrapper>(std::move(input), std::move(input_binder));
		node->where_clause = FilterCondition(table);
		SelectStatement select;
		select.node = std::move(node);

		auto filter_binder = Binder::CreateBinder(enforcement.context, &binder, BinderType::VIEW_BINDER);
		result = filter_binder->Bind(select.Cast<SQLStatement>()).plan;
	} catch (std::exception &ex) {
		PolicyError::RethrowBind(ex, StringUtil::Format("row filter %s to table %s", FilterNames(table), table.name));
	}
	result->ResolveOperatorTypes();
	auto bindings = result->GetColumnBindings();
	D_ASSERT(bindings.size() == columns.size());
	for (idx_t i = 0; i < columns.size(); i++) {
		columns[i].binding = bindings[i];
	}

	// the tables that the filters read get their own policies, on the next level
	auto nested_filtered_by = filtered_by;
	nested_filtered_by.push_back(table.name);
	Collect(result, original_get, nested_filtered_by, next_level);
	return result;
}

} // namespace duckdb
