#include "scan_protection.hpp"

#include "duckdb/common/string_util.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/operator/logical_get.hpp"
#include "duckdb/planner/operator/logical_projection.hpp"
#include "duckdb/planner/operator/logical_secure_view.hpp"
#include "mask_binder.hpp"

namespace duckdb {

void ProtectScan(ClientContext &context, Binder &binder, unique_ptr<LogicalOperator> &scan,
                 const ResolvedTable &table) {
	if (!table.row_filters.empty()) {
		vector<string> names;
		for (auto &filter : table.row_filters) {
			names.push_back(filter.get().name);
		}
		throw NotImplementedException("access_policies: cannot read table %s: row filters (%s) are not supported yet",
		                              table.name, DisplayNames(names));
	}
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
	if (!any_mask) {
		return;
	}
	get.ResolveOperatorTypes();
	auto types = get.types;
	auto original_index = get.table_index;
	get.table_index = binder.GenerateTableIndex();
	auto bindings = get.GetColumnBindings();
	D_ASSERT(bindings.size() == types.size());

	vector<unique_ptr<Expression>> expressions;
	vector<string> applied;
	for (idx_t i = 0; i < bindings.size(); i++) {
		BoundColumnRefExpression value(types[i], bindings[i]);
		if (i < masks.size() && masks[i]) {
			auto &column_name = table.column_names[column_ids[i].GetPrimaryIndex()];
			expressions.push_back(BindMask(context, binder, *masks[i], value, table.name + "." + column_name));
			applied.push_back(StringUtil::Format("%s on %s", DisplayNames({masks[i]->name}), column_name));
		} else {
			expressions.push_back(value.Copy());
		}
	}
	auto projection = make_uniq<LogicalProjection>(original_index, std::move(expressions));
	projection->children.push_back(std::move(scan));
	auto label = StringUtil::Format("access_policies: %s (masks: %s)", table.name, StringUtil::Join(applied, ", "));
	scan = make_uniq<LogicalSecureView>(label, std::move(projection));
}

} // namespace duckdb
