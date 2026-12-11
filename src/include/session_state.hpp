//===----------------------------------------------------------------------===//
//                         access_policies
//
// session_state.hpp
//
// The policies of one connection, its `visible` allow-list, and whether they are locked.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/main/client_context_state.hpp"
#include "policy_config.hpp"

namespace duckdb {

struct EnforcementContext;

//! What a policy statement creates or drops
enum class PolicyKind : uint8_t { MASK, ROW_FILTER };

//! Holds the policies of a connection, which its CREATE TEMP ... POLICY statements create and SET access_policies gives
//! a `visible` allow-list, until the host locks them with SET lock_access_policies = true. It is the source of truth
//! for enforcement
class AccessPoliciesState : public ClientContextState {
public:
	AccessPoliciesState();
	~AccessPoliciesState() override;

	//! The state of the connection, created if it has none yet
	static AccessPoliciesState &GetOrCreate(ClientContext &context);
	//! The policies of the connection, or nullptr when it has none
	static shared_ptr<const AccessPolicies> CurrentPolicies(ClientContext &context);
	//! The enforcement context of the statement being planned, or nullptr when the connection has no policies. The
	//! one way to it: it refuses the statement when some table functions could not be guarded
	static optional_ptr<EnforcementContext> Enforcement(ClientContext &context);
	//! Refuses a policy statement (`what`) once the policies are locked
	static void CheckUnlocked(ClientContext &context, const string &what);

	//! Adds a policy. Throws when the policies are locked, or when a policy has its name
	void CreateMask(MaskPolicy mask);
	void CreateRowFilter(RowFilterPolicy filter);
	//! Drops a policy of the kind by name. Throws when the policies are locked, or when it does not exist (unless
	//! `if_exists`)
	void Drop(PolicyKind kind, const string &name, bool if_exists);
	//! The callback of SET and RESET access_policies (NULL for RESET). Throws when the policies are locked, or when
	//! the setting already has a value
	void SetVisible(ClientContext &context, const Value &value);
	//! The callback of SET and RESET lock_access_policies. Once locked, the policies and the lock cannot change
	void SetLock(const Value &value);

	//! The enforcement context lives for one statement
	void StatementBegin(ClientContext &context) override;
	void QueryEnd() override;
	//! With `visible`, the errors of a statement that names hidden objects are raised again on a rebind, as for missing
	//! ones (HiddenNames::Rewrite)
	bool CanRequestRebind() override;
	RebindQueryInfo OnPlanningError(ClientContext &context, SQLStatement &statement, ErrorData &error) override;
	//! Throws the error that OnPlanningError kept for the rebind, if any
	static void ThrowPendingError(ClientContext &context);
	//! A prepared statement is planned again on every execution while policies are active: tags and policies may have
	//! changed since it was prepared
	RebindQueryInfo OnRebindPreparedStatement(ClientContext &context, BindPreparedStatementCallbackInfo &info,
	                                          RebindQueryInfo current_rebind) override;

private:
	static optional_ptr<AccessPoliciesState> Get(ClientContext &context);
	shared_ptr<const AccessPolicies> GetPolicies() const;
	//! Replaces the policies by a changed copy. Throws when they are locked
	void Change(const string &what, const std::function<void(AccessPolicies &policies)> &change);

	mutable mutex lock;
	//! Never nullptr
	shared_ptr<const AccessPolicies> policies;
	bool locked = false;
	//! Only used by the thread that plans the connection's queries
	unique_ptr<EnforcementContext> enforcement;
	//! The error to raise on the rebind
	unique_ptr<ErrorData> pending_error;
};

//! The callback of the `access_policies` setting, for SET and RESET in every scope
void SetAccessPolicies(ClientContext &context, SetScope scope, Value &parameter);

//! The callback of the `lock_access_policies` setting, for SET and RESET in every scope
void SetLockAccessPolicies(ClientContext &context, SetScope scope, Value &parameter);

} // namespace duckdb
