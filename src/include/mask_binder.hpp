//===----------------------------------------------------------------------===//
//                         access_policies
//
// mask_binder.hpp
//
// Binds the SQL of a mask for one column.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/planner/expression/bound_columnref_expression.hpp"
#include "policy_config.hpp"

namespace duckdb {

class Binder;

//! Binds the mask for a column: the parameter of its overload is the column's real value, and the result is cast back
//! to the column's type. A failing cast raises an error that names the policy and the column, and the column's
//! statistics never pass through the result. `column` names the column in errors
unique_ptr<Expression> BindMask(ClientContext &context, Binder &binder, const MaskPolicy &mask,
                                const BoundColumnRefExpression &value, const string &column);

} // namespace duckdb
