//===----------------------------------------------------------------------===//
//                         access_policies
//
// own_setting.hpp
//
// With `visible`, the policies' own setting is hidden as an unknown setting: its value names the objects that are
// visible, and with them the catalogs and schemas where others are hidden. SHOW, current_setting() and
// duckdb_settings() behave as for a setting that doesn't exist; SET and RESET refuse to change it either way.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"

namespace duckdb {

class ShowRef;

namespace OwnSetting {

//! Whether a setting name is the policies' own
bool IsOwnSetting(const string &name);
//! SHOW of the setting, among the SHOW references of a statement, shows what SHOW of an unknown setting does. Mirrors
//! DuckDB (Binder::Bind(ShowRef), bind_showref.cpp): it then describes a table of that name, or (with show_behavior =
//! 'setting') raises its error
void HideInShow(ClientContext &context, const vector<reference<ShowRef>> &shows);
//! current_setting() of the setting fails as for an unknown setting
void CheckCurrentSetting(BindScalarFunctionInput &input);

} // namespace OwnSetting

} // namespace duckdb
