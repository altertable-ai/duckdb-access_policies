//===----------------------------------------------------------------------===//
//                         access_policies
//
// hidden_renames.hpp
//
// How one name of a hidden object fails as the name of a missing one: its hidden part is replaced, before DuckDB binds
// it, by a name that no entry has and that can't be guessed. DuckDB then raises the error of a missing name, and the
// hidden name is written back into it. Only for the names that resolve as the session resolves them (the others fail
// on the lookups that hide entries, see hidden_names.hpp).
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/common/optional.hpp"
#include "hidden_lookups.hpp"

namespace duckdb {

struct StatementName;
class Visibility;

//! Names that replaced hidden ones, as (missing, hidden)
using RenamedNames = vector<pair<string, string>>;

//! What a name of a statement stands for, for a session that doesn't see what is hidden
struct ClassifiedName {
	//! The name that the session resolves it to, when DuckDB finds its qualifier ambiguous between a catalog and a
	//! schema that are not both visible
	optional<QualifiedName> rewritten;
	//! What the name (rewritten) hides
	optional<HiddenName> hidden;
	//! The part of the name (rewritten) that a missing name replaces: the one that names what is hidden, when it is
	//! written, in a name that resolves as the session resolves names
	optional_idx replaced_part;
};

//! What Rename did to a name
struct RenamedName {
	//! Whether the name changed in the statement: it was rewritten, or its hidden part replaced
	bool changed = false;
	//! Whether its hidden part was replaced, and the pair recorded
	bool replaced = false;
	//! What it hides, when that was looked up
	optional<HiddenName> hidden;
};

namespace HiddenRenames {

//! Classifies the name, which is left as it is. The errors of the lookups are raised
ClassifiedName Classify(Visibility &visibility, const StatementName &name);
//! Rewrites the name as Classify says, and replaces its hidden part by a name that no entry has, recording the pair.
//! A name that isn't replaced is looked up only when it reads a table at another snapshot (the lookups that hide
//! entries need to know the tables hidden there)
RenamedName Rename(Visibility &visibility, StatementName &name, RenamedNames &renamed);
//! Only the rewrite of a name whose first part is both a catalog and a schema, not both visible: for the names of
//! a table reference that a table function replaced itself with, which are not replaced
bool Disambiguate(Visibility &visibility, StatementName &name);
//! For the name of an entry of `type` that a function takes as a string and resolves on its own: when its first part
//! is both a catalog and a schema that are not both visible, the name that the session resolves it to, with its
//! catalog and schema. Raises DuckDB's error for a missing entry when DuckDB finds the name ambiguous and there is
//! none. Nothing for any other name
optional<string> ResolveAmbiguous(Visibility &visibility, const string &written, CatalogType type);
//! The error with the names that replaced hidden ones written back
ErrorData Restore(const ErrorData &error, const RenamedNames &renamed);

} // namespace HiddenRenames

} // namespace duckdb
