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

struct EnforcementContext;

//! Holds the value of the `access_policies` setting of a connection. It is the source of truth for enforcement: the
//! setting itself is only how the host hands the value over, and the value can be set once.
class AccessPoliciesState : public ClientContextState {
public:
	AccessPoliciesState();
	~AccessPoliciesState() override;

	//! The state of the connection, created if it has none yet
	static AccessPoliciesState &GetOrCreate(ClientContext &context);
	//! The latched policies of the connection, or nullptr when the setting has no value
	static shared_ptr<const AccessPolicies> LatchedPolicies(ClientContext &context);
	//! The enforcement context of the statement being planned, or nullptr when the connection has no policies. The
	//! one way to it: it refuses the statement when some table functions could not be guarded
	static optional_ptr<EnforcementContext> Enforcement(ClientContext &context);

	//! Latches the value of the setting (NULL for RESET). Throws when it already has one
	void Latch(ClientContext &context, const Value &value);

	//! The enforcement context lives for one statement
	void StatementBegin(ClientContext &context) override;
	void QueryEnd() override;
	//! With `visible`, catalog errors are raised again without their suggestions, on a rebind
	bool CanRequestRebind() override;
	RebindQueryInfo OnPlanningError(ClientContext &context, SQLStatement &statement, ErrorData &error) override;
	//! Throws the error that OnPlanningError kept for the rebind, if any
	static void ThrowPendingError(ClientContext &context);
	//! A prepared statement is planned again on every execution while policies are active: tags may have changed
	//! since, and it may have been prepared before the setting was set
	RebindQueryInfo OnRebindPreparedStatement(ClientContext &context, BindPreparedStatementCallbackInfo &info,
	                                          RebindQueryInfo current_rebind) override;

private:
	static optional_ptr<AccessPoliciesState> Get(ClientContext &context);
	shared_ptr<const AccessPolicies> GetPolicies() const;

	mutable mutex lock;
	shared_ptr<const AccessPolicies> policies;
	//! Only used by the thread that plans the connection's queries
	unique_ptr<EnforcementContext> enforcement;
	//! The message and extra info of the error to raise on the rebind
	unique_ptr<pair<string, unordered_map<string, string>>> pending_error;
};

//! The callback of the `access_policies` setting, for SET and RESET in every scope
void SetAccessPolicies(ClientContext &context, SetScope scope, Value &parameter);

} // namespace duckdb
