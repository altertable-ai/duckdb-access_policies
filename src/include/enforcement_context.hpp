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
#include "path_guard.hpp"
#include "policy_config.hpp"
#include "policy_resolver.hpp"
#include "visibility.hpp"

namespace duckdb {

struct EnforcementContext {
	EnforcementContext(ClientContext &context_p, shared_ptr<const AccessPolicies> policies_p)
	    : context(context_p), policies(std::move(policies_p)), paths(context), resolver(context, *policies) {
		if (policies->visible) {
			visibility = make_uniq<Visibility>(context, policies->visible);
			paths.SetVisibility(*visibility);
		}
	}

	ClientContext &context;
	shared_ptr<const AccessPolicies> policies;
	PathGuard paths;
	PolicyResolver resolver;
	//! What the statement may see, or nullptr without `visible`
	unique_ptr<Visibility> visibility;
};

} // namespace duckdb
