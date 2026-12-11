//===----------------------------------------------------------------------===//
//                         access_policies
//
// enforcement_context.hpp
//
// What enforcing the policies of a connection needs while one statement is planned. It lives for one statement, so
// the closed paths and the policies of each table are read at most once per statement, and tag changes made by
// other connections apply from the next statement on.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "hidden_names.hpp"
#include "path_guard.hpp"
#include "policy_config.hpp"
#include "policy_resolver.hpp"
#include "visibility.hpp"
#include "visibility_guard.hpp"

namespace duckdb {

struct EnforcementContext {
	EnforcementContext(ClientContext &context_p, shared_ptr<const AccessPolicies> policies_p)
	    : context(context_p), policies(std::move(policies_p)), visibility(context, policies->visible),
	      hidden_names(visibility), paths(context, visibility), resolver(context, *policies) {
	}

	//! Whether errors and plans name the policies that apply. Not with `visible`, where the policies are not readable:
	//! they would name what the session can't see
	bool NamesPolicies() const {
		return !visibility.Restricts();
	}

	ClientContext &context;
	shared_ptr<const AccessPolicies> policies;
	//! What the statement may see: everything without `visible`
	Visibility visibility;
	//! With `visible`: the hidden names of the statement, from its bind to its errors
	HiddenNames hidden_names;
	//! With `visible`: what the checks keep about the statement being bound
	VisibilityGuard::BindState bind_state;
	PathGuard paths;
	PolicyResolver resolver;
};

} // namespace duckdb
