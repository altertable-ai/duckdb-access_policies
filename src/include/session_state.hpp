//===----------------------------------------------------------------------===//
//                         access_policies
//
// session_state.hpp
//
// The policies latched on one connection.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "policy_config.hpp"

namespace duckdb {

static constexpr const char *ACCESS_POLICIES_SETTING = "access_policies";

//! Holds the value of the `access_policies` setting of a connection. It is the source of truth for enforcement: the
//! setting itself is only how the host hands the value over, and the value can be set once.
class AccessPoliciesState : public ClientContextState {
public:
	//! The state of the connection, or nullptr when the extension has not registered one on it yet
	static optional_ptr<AccessPoliciesState> Get(ClientContext &context);
	//! Registers the state on the connection (idempotent)
	static void Register(ClientContext &context);

	//! Whether the setting has a value - it cannot change once it does
	bool IsLatched() const;
	//! The latched policies, or nullptr when the setting has no value
	shared_ptr<const AccessPolicies> GetPolicies() const;
	//! The latched policies, if there is at least one policy
	shared_ptr<const AccessPolicies> GetActivePolicies() const;
	//! Latches the value. Throws when it already has one
	void Latch(shared_ptr<const AccessPolicies> policies);

	//! A prepared statement is planned again on every execution while policies are active: tags may have changed
	//! since, and it may have been prepared before the setting was set
	bool CanRequestRebind() override {
		return false;
	}
	RebindQueryInfo OnRebindPreparedStatement(ClientContext &context, BindPreparedStatementCallbackInfo &info,
	                                          RebindQueryInfo current_rebind) override;

private:
	mutable mutex lock;
	shared_ptr<const AccessPolicies> policies;
};

//! The callback of the `access_policies` setting, for SET and RESET in every scope
void SetAccessPolicies(ClientContext &context, SetScope scope, Value &parameter);

} // namespace duckdb
