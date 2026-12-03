#include "session_state.hpp"

#include "duckdb/main/client_context.hpp"

namespace duckdb {

static constexpr const char *STATE_KEY = "access_policies";

optional_ptr<AccessPoliciesState> AccessPoliciesState::Get(ClientContext &context) {
	auto state = context.registered_state->Get<AccessPoliciesState>(STATE_KEY);
	return state.get();
}

void AccessPoliciesState::Register(ClientContext &context) {
	context.registered_state->GetOrCreate<AccessPoliciesState>(STATE_KEY);
}

bool AccessPoliciesState::IsLatched() const {
	lock_guard<mutex> guard(lock);
	return policies != nullptr;
}

shared_ptr<const AccessPolicies> AccessPoliciesState::GetPolicies() const {
	lock_guard<mutex> guard(lock);
	return policies;
}

shared_ptr<const AccessPolicies> AccessPoliciesState::GetActivePolicies() const {
	lock_guard<mutex> guard(lock);
	if (!policies || !policies->HasPolicies()) {
		return nullptr;
	}
	return policies;
}

void AccessPoliciesState::Latch(shared_ptr<const AccessPolicies> new_policies) {
	lock_guard<mutex> guard(lock);
	if (policies) {
		throw PermissionException("\"%s\" is already set for this connection and cannot be changed",
		                          ACCESS_POLICIES_SETTING);
	}
	policies = std::move(new_policies);
}

RebindQueryInfo AccessPoliciesState::OnRebindPreparedStatement(ClientContext &context,
                                                               BindPreparedStatementCallbackInfo &info,
                                                               RebindQueryInfo current_rebind) {
	if (GetActivePolicies()) {
		return RebindQueryInfo::ATTEMPT_TO_REBIND;
	}
	return current_rebind;
}

void SetAccessPolicies(ClientContext &context, SetScope scope, Value &parameter) {
	if (scope == SetScope::GLOBAL) {
		throw PermissionException("\"%s\" can only be set for a connection (SET or SET SESSION), not with SET GLOBAL",
		                          ACCESS_POLICIES_SETTING);
	}
	AccessPoliciesState::Register(context);
	auto state = AccessPoliciesState::Get(context);
	if (state->IsLatched()) {
		// this covers SET, SET SESSION and RESET: the value cannot change once it is set
		throw PermissionException("\"%s\" is already set for this connection and cannot be changed or reset",
		                          ACCESS_POLICIES_SETTING);
	}
	if (parameter.IsNull()) {
		// RESET of a setting that has no value: nothing to do
		return;
	}
	state->Latch(AccessPolicies::Parse(StringValue::Get(parameter)));
}

} // namespace duckdb
