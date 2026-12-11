//===----------------------------------------------------------------------===//
//                         access_policies
//
// session_path.hpp
//
// `visible` over the current schema and the search path of the session, where it resolves the names that don't name
// their schema: both stay on visible schemas. Each check does nothing without `visible`.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/common/enums/set_scope.hpp"

namespace duckdb {

class Visibility;

namespace SessionPath {

//! SET of the setting `name` to `value`, when it is the schema (USE too) or the search path: a hidden catalog or
//! schema fails as a missing one. Where DuckDB reads a name as a hidden catalog or a hidden schema and the session as
//! the visible schema or catalog of the same name, the value becomes what the session sets, with its catalogs
void ResolveSet(Visibility &visibility, const Identifier &name, SetScope scope, Value &value);
//! RESET of the setting `name`, when it is the schema or the search path: refused when the default schema it goes back
//! to is hidden
void CheckReset(Visibility &visibility, const Identifier &name, SetScope scope);
//! Visibility policies are created and dropped only where the connection's current schema and search path stay
//! visible: the session would otherwise resolve names in a schema it can't see. `what` names the statement, for the
//! error (`visibility policy "v"`)
void CheckSession(Visibility &visibility, const string &what);

} // namespace SessionPath

} // namespace duckdb
