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

namespace duckdb {

struct ClosedPath {
	//! The path, normalized (see PathGuard::Normalize)
	string path;
	//! What the path is, for error messages
	string description;
};

class PathGuard {
public:
	//! Every closed path, as currently attached
	static vector<ClosedPath> GetClosedPaths(ClientContext &context);
	//! Throws when `path`, or any path the glob pattern `path` can match, is a closed path or lies under one.
	//! `what` names the operation in the error
	static void Check(ClientContext &context, const vector<ClosedPath> &closed, const string &path, const string &what);
	//! Checks every string found in the value, including inside lists and structs
	static void CheckValue(ClientContext &context, const vector<ClosedPath> &closed, const Value &value,
	                       const string &what);

	//! The forms a path can take once resolved: relative paths are resolved against the working directory and every
	//! entry of file_search_path, symbolic links are followed where the path exists, and the result is lowercased
	static vector<string> Normalize(ClientContext &context, const string &path,
	                                const vector<string> &extra_bases = vector<string>());
	//! Whether a normalized pattern can match the normalized path or a path under it
	static bool PatternReaches(const string &pattern, const string &path);
};

} // namespace duckdb
