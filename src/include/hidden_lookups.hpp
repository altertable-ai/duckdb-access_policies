//===----------------------------------------------------------------------===//
//                         access_policies
//
// hidden_lookups.hpp
//
// Which part of a name is hidden by `visible`, as DuckDB would resolve the name; and the lookups, installed on a
// binder, that make the entries that are not visible fail as missing ones.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/common/optional.hpp"
#include "duckdb/parser/qualified_name.hpp"

namespace duckdb {

class AtClause;
class Binder;
class Visibility;

//! What part of a name is not visible
enum class HiddenPart : uint8_t {
	//! The catalog, whether the entry exists or not
	CATALOG,
	//! The schema, in a visible catalog, whether the entry exists or not
	SCHEMA,
	//! The entry, in a visible schema
	ENTRY
};

//! A name that names something hidden
struct HiddenName {
	HiddenPart part;
	//! The part of the name as written that names what is hidden, when it is written (a catalog or schema found on
	//! the search path is not)
	optional_idx component;
	//! Whether the name as written names its catalog
	bool names_catalog;
};

//! Proof that the lookups installed on a binder are still its own: DuckDB replaces them on some of its binds
using HidingLookupToken = shared_ptr<const bool>;

namespace HiddenLookups {

//! What is hidden in the name, as written, of a schema (with or without its catalog, or of a catalog alone). Nothing
//! when everything it names is visible, or when it names nothing: DuckDB raises its own error. The errors of the
//! lookups are raised
optional<HiddenName> FindSchema(Visibility &visibility, const QualifiedName &written);
//! What is hidden in the name, as written, of an entry of `type`. A name without a schema resolves in `schema` when it
//! is given, and on the search path otherwise. A table read `at_clause` is the one that has the name at that snapshot:
//! a DuckLake table there is visible for what it is now (Visibility::TableVisibleAt)
optional<HiddenName> FindEntry(Visibility &visibility, const QualifiedName &written, CatalogType type,
                               optional_ptr<const QualifiedName> schema = nullptr,
                               optional_ptr<AtClause> at_clause = nullptr);
//! FindSchema for a schema, FindEntry for another type
optional<HiddenName> Find(Visibility &visibility, const QualifiedName &written, CatalogType type,
                          optional_ptr<const QualifiedName> schema = nullptr,
                          optional_ptr<AtClause> at_clause = nullptr);

//! Makes the binder, and the binders it creates, raise HiddenEntryError on the entries that are not visible
HidingLookupToken Install(Binder &binder, ClientContext &context);
//! Whether the lookups that Install returned `token` for are still those of the binder
bool Installed(Binder &binder, const HidingLookupToken &token);
//! The error raised by the lookups that Install sets up: DuckDB's error for a missing entry, marked
CatalogException HiddenEntryError(CatalogType type, const string &name);
bool IsHiddenEntryError(const ErrorData &error);

} // namespace HiddenLookups

} // namespace duckdb
