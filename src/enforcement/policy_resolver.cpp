#include "policy_resolver.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/common/string_util.hpp"
#include "duckdb/main/attached_database.hpp"
#include "policy_errors.hpp"

namespace duckdb {

bool ResolvedTable::Matched() const {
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

vector<string> ResolvedTable::PolicyNames() const {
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

PolicyResolver::PolicyResolver(ClientContext &context_p, const AccessPolicies &policies_p)
    : context(context_p), policies(policies_p) {
}

idx_t PolicyResolver::Add(TableCatalogEntry &table, optional<TableVersion> version) {
	auto &table_handles = handles[&table];
	for (auto handle : table_handles) {
		if (targets[handle].version == version) {
			return handle;
		}
	}
	targets.push_back({table, std::move(version)});
	table_handles.push_back(targets.size() - 1);
	return targets.size() - 1;
}

const ResolvedTable &PolicyResolver::Get(idx_t handle) {
	D_ASSERT(handle < targets.size());
	if (handle >= resolved.size()) {
		ResolvePending();
	}
	return *resolved[handle];
}

void PolicyResolver::ResolvePending() {
	auto first = resolved.size();
	// the tags of the DuckLake tables, read once per catalog
	vector<optional<DuckLakeTableTags>> tags(targets.size() - first);
	vector<pair<reference<AttachedDatabase>, vector<idx_t>>> by_database;
	for (idx_t i = first; i < targets.size(); i++) {
		auto &catalog = targets[i].table.get().ParentCatalog();
		if (!DuckLakeMetadata::IsDuckLake(catalog) ||
		    !policies.CouldMatchCatalog(catalog.GetName().GetIdentifierName())) {
			continue;
		}
		auto &database = catalog.GetAttached();
		auto entry = std::find_if(by_database.begin(), by_database.end(),
		                          [&](const pair<reference<AttachedDatabase>, vector<idx_t>> &candidate) {
			                          return &candidate.first.get() == &database;
		                          });
		if (entry == by_database.end()) {
			by_database.emplace_back(database, vector<idx_t> {i});
		} else {
			entry->second.push_back(i);
		}
	}
	for (auto &entry : by_database) {
		vector<DuckLakeTableRequest> requests;
		for (auto i : entry.second) {
			auto &table = targets[i].table.get();
			requests.push_back(
			    {table.ParentSchema().name.GetIdentifierName(), table.name.GetIdentifierName(), targets[i].version});
		}
		auto result = DuckLakeMetadata::ReadTags(context, entry.first.get(), requests);
		for (idx_t r = 0; r < requests.size(); r++) {
			tags[entry.second[r] - first] = std::move(result[r]);
		}
	}
	for (idx_t i = first; i < targets.size(); i++) {
		auto &table_tags = tags[i - first];
		resolved.push_back(make_uniq<ResolvedTable>(ResolveTable(targets[i], table_tags ? &*table_tags : nullptr)));
	}
}

vector<string> PolicyResolver::LatestTablePath(const string &display_name, vector<string> table_path,
                                               const DuckLakeTableTags &tags) {
	auto &catalog = table_path[0];
	switch (tags.status) {
	case DuckLakeTableStatus::SNAPSHOT_MISSING:
		throw PermissionException(PolicyError::Format(
		    "cannot find the snapshot of DuckLake catalog \"%s\" that table %s is read at, so its policies cannot be "
		    "checked (a transaction that changes the schema of DuckLake catalog \"%s\" can read its tables once it "
		    "commits)",
		    catalog, display_name, catalog));
	case DuckLakeTableStatus::SNAPSHOT_AMBIGUOUS:
		throw PermissionException(PolicyError::Format(
		    "cannot tell the snapshot of DuckLake catalog \"%s\" that table %s is read at, so its policies cannot be "
		    "checked (a read AT (TIMESTAMP => ...) needs snapshot times that increase with snapshot ids, and no "
		    "schema change after the snapshot the transaction reads, in it or committed since; AT (VERSION => ...) "
		    "has no such limit)",
		    catalog, display_name));
	case DuckLakeTableStatus::TABLE_MISSING:
		throw PermissionException(
		    PolicyError::Format("cannot find table %s in the metadata of its DuckLake catalog, so "
		                        "its policies cannot be checked",
		                        display_name));
	case DuckLakeTableStatus::DROPPED_SINCE:
		throw PermissionException(
		    PolicyError::Format("table %s no longer exists at the latest snapshot of its DuckLake "
		                        "catalog, so its policies cannot be checked",
		                        display_name));
	case DuckLakeTableStatus::FOUND:
		break;
	}
	// names in policies refer to the latest snapshot: the table may have been renamed since
	table_path[1] = tags.latest_schema;
	table_path[2] = tags.latest_table;
	return table_path;
}

vector<PolicyResolver::ColumnMetadata>
PolicyResolver::LatestColumns(const string &display_name, TableCatalogEntry &table, const DuckLakeTableTags &tags) {
	// the metadata is read at the snapshot that the extension derives, the table at the one DuckLake reads: when the
	// columns differ, they could be matched to the wrong policies
	auto differ = [&]() {
		return PermissionException(PolicyError::Format("the columns of table %s differ from those in the metadata of "
		                                               "its DuckLake catalog at the snapshot it is read at, so its "
		                                               "policies cannot be checked",
		                                               display_name));
	};
	auto &columns = table.GetColumns();
	if (columns.LogicalColumnCount() != tags.read_columns.size()) {
		throw differ();
	}
	vector<ColumnMetadata> result;
	for (auto &column : columns.Logical()) {
		auto &read = tags.read_columns[result.size()];
		if (read.name != column.Name().GetIdentifierName()) {
			throw differ();
		}
		auto latest = tags.latest_column_names.find(read.id);
		if (latest == tags.latest_column_names.end()) {
			throw PermissionException(PolicyError::Format(
			    "column %s of table %s no longer exists at the latest snapshot of its DuckLake catalog, so its "
			    "policies cannot be checked",
			    read.name, display_name));
		}
		ColumnMetadata metadata;
		metadata.latest_name = latest->second;
		auto column_tags = tags.column_tags.find(read.id);
		if (column_tags != tags.column_tags.end()) {
			metadata.tags = &column_tags->second;
		}
		result.push_back(std::move(metadata));
	}
	return result;
}

optional_ptr<const MaskPolicy> PolicyResolver::MatchMask(const vector<string> &column_path,
                                                         optional_ptr<const vector<MetadataTag>> tags,
                                                         const string &display_name) const {
	optional_ptr<const MaskPolicy> mask;
	for (auto &candidate : policies.masks) {
		if (!candidate.selector.Matches(column_path, tags)) {
			continue;
		}
		if (mask) {
			throw PermissionException(PolicyError::Format("column %s is matched by more than one mask (%s), so the "
			                                              "query is refused",
			                                              display_name,
			                                              PolicyError::Names({mask->name, candidate.name})));
		}
		mask = &candidate;
	}
	return mask;
}

ResolvedTable PolicyResolver::ResolveTable(const Target &target, optional_ptr<const DuckLakeTableTags> tags) const {
	auto &table = target.table.get();
	vector<string> table_path {table.ParentCatalog().GetName().GetIdentifierName(),
	                           table.ParentSchema().name.GetIdentifierName(), table.name.GetIdentifierName()};
	ResolvedTable result;
	result.name = StringUtil::Join(table_path, ".");
	vector<ColumnMetadata> metadata;
	if (tags) {
		table_path = LatestTablePath(result.name, std::move(table_path), *tags);
		metadata = LatestColumns(result.name, table, *tags);
	}

	for (auto &column : table.GetColumns().Logical()) {
		auto column_name = column.Name().GetIdentifierName();
		auto column_path = table_path;
		column_path.push_back(column_name);
		optional_ptr<const vector<MetadataTag>> column_tags;
		if (tags) {
			auto &latest = metadata[result.column_names.size()];
			column_path.back() = latest.latest_name;
			column_tags = latest.tags;
		}
		auto display = result.name + "." + column_name;
		auto mask = MatchMask(column_path, column_tags, display);
		if (mask && column.Generated()) {
			throw NotImplementedException(PolicyError::Format("mask \"%s\" matches generated column %s, which "
			                                                  "cannot be masked",
			                                                  mask->name, display));
		}
		result.column_names.push_back(column_name);
		result.column_masks.push_back(mask);
	}

	auto table_tags = tags ? &tags->table_tags : nullptr;
	for (auto &filter : policies.row_filters) {
		if (filter.selector.Matches(table_path, table_tags)) {
			result.row_filters.push_back(filter);
		}
	}
	return result;
}

} // namespace duckdb
