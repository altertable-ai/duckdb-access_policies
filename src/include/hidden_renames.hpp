//===----------------------------------------------------------------------===//
//                         access_policies
//
// hidden_renames.hpp
//
// How one name of a hidden object fails as the name of a missing one: its hidden part is replaced, before DuckDB binds
// it, by a name that no entry has and that can't be guessed. DuckDB then raises the error of a missing name, and the
// hidden name is written back into it. Not for a name that may be that of a CTE, which fails on the lookups that hide
// entries if it is none (see hidden_names.hpp).
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/common/optional.hpp"
#include "hidden_lookups.hpp"

namespace duckdb {

class CatalogEntryRetriever;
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
	//! The part of the name (rewritten) that a missing name replaces: the one that names what is hidden. None in a name
	//! that may be that of a CTE
	optional_idx replaced_part;
};

//! What Rename did to a name
struct RenamedName {
	//! Whether the name changed in the statement: it was rewritten, or its hidden part replaced
	bool changed = false;
	//! Whether its hidden part was replaced, and the pair recorded
	bool replaced = false;
	//! What it hides
	optional<HiddenName> hidden;
};

namespace HiddenRenames {

//! Classifies the name, which is left as it is, resolved with the search path of `retriever` (that of the session, or
//! of the definition the name is in). The errors of the lookups are raised
ClassifiedName Classify(Visibility &visibility, CatalogEntryRetriever &retriever, const StatementName &name);
//! Rewrites the name as Classify says, and replaces its hidden part by a name that no entry has, recording the pair
RenamedName Rename(Visibility &visibility, CatalogEntryRetriever &retriever, StatementName &name,
                   RenamedNames &renamed);
//! Rename for a name that the session resolves
RenamedName Rename(Visibility &visibility, StatementName &name, RenamedNames &renamed);
//! For the name of an entry of `type` that a function takes as a string and resolves on its own: when its first part
//! is both a catalog and a schema that are not both visible, the name that the session resolves it to, with its
//! catalog and schema. Raises DuckDB's error for a missing entry when DuckDB finds the name ambiguous and there is
//! none. Nothing for any other name
optional<string> ResolveAmbiguous(Visibility &visibility, const string &written, CatalogType type);
//! The error with the names that replaced hidden ones written back
ErrorData Restore(const ErrorData &error, const RenamedNames &renamed);

} // namespace HiddenRenames

} // namespace duckdb
