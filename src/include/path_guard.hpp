//===----------------------------------------------------------------------===//
//                         access_policies
//
// path_guard.hpp
//
// Paths that a connection with policies may not read or write directly: the data paths of DuckLake catalogs and the
// files of attached databases (which hold the DuckLake metadata and the tables of native catalogs).
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/common/optional.hpp"

namespace duckdb {

class Visibility;

struct ClosedPath {
	//! The path, normalized: absolute, lowercased, and remote paths without their scheme
	string path;
	//! What the path is, for error messages
	string description;
};

//! Checks the paths one statement uses. The closed paths are read on the first check, once per statement: no
//! statement of a connection with policies can attach or detach a database
class PathGuard {
public:
	//! With `visible` (`visibility` given), the errors don't name the catalogs that are not visible
	PathGuard(ClientContext &context, optional_ptr<Visibility> visibility);

	//! Throws when `path`, or any path the glob pattern `path` can match, is a closed path or lies under one.
	//! `what` names the operation in the error
	void Check(const string &path, const string &what);
	//! Checks every string found in the value, including inside lists and structs. Refuses a value of a type that could
	//! carry a path in a form this cannot read (VARIANT, BLOB, ...)
	void CheckValue(const Value &value, const string &what);

private:
	const vector<ClosedPath> &ClosedPaths();

	ClientContext &context;
	optional_ptr<Visibility> visibility;
	optional<vector<ClosedPath>> closed;
};

} // namespace duckdb
