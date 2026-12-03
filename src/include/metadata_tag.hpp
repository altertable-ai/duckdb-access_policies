//===----------------------------------------------------------------------===//
//                         access_policies
//
// metadata_tag.hpp
//
// A tag on a DuckLake table or column, as read from the metadata catalog and as matched by policies.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/common/optional.hpp"

namespace duckdb {

struct MetadataTag {
	string key;
	optional<string> value;
};

} // namespace duckdb
