//===----------------------------------------------------------------------===//
//                         access_policies
//
// type_oids.hpp
//
// duckdb_types() gives the oid of a built-in type to its first row over all the catalogs, which may be the row of a
// hidden catalog: over the visible rows, the oids are given again as the function gives them.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/common/table_index.hpp"

namespace duckdb {

class LogicalGet;
class LogicalOperator;

namespace TypeOids {

//! The projection over `filter` (which keeps the visible rows of the scan `get`) that gives the oids again. It takes
//! the table index that the scan had (`scan_index`), so that the operators above still find their columns: the scan
//! has a new one. `visible_columns` are the columns of the scan that the operators above read; the positions are
//! those of the type_oid, internal and logical_type columns among the columns of the scan
unique_ptr<LogicalOperator> GiveAgain(LogicalGet &get, unique_ptr<LogicalOperator> filter, TableIndex scan_index,
                                      idx_t visible_columns, idx_t oid_position, idx_t internal_position,
                                      idx_t logical_type_position);

} // namespace TypeOids

} // namespace duckdb
