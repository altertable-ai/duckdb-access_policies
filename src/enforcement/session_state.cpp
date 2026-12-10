#include "session_state.hpp"

#include "duckdb/main/client_context.hpp"
#include "bind_wrappers.hpp"
#include "enforcement_context.hpp"
#include "policy_errors.hpp"
#include "visibility_errors.hpp"

namespace duckdb {

static constexpr const char *STATE_KEY = "access_policies";

AccessPoliciesState::AccessPoliciesState() = default;
AccessPoliciesState::~AccessPoliciesState() = default;

optional_ptr<AccessPoliciesState> AccessPoliciesState::Get(ClientContext &context) {
	return context.registered_state->Get<AccessPoliciesState>(STATE_KEY).get();
}

AccessPoliciesState &AccessPoliciesState::GetOrCreate(ClientContext &context) {
	return *context.registered_state->GetOrCreate<AccessPoliciesState>(STATE_KEY);
}

shared_ptr<const AccessPolicies> AccessPoliciesState::GetPolicies() const {
	lock_guard<mutex> guard(lock);
	return policies;
}

shared_ptr<const AccessPolicies> AccessPoliciesState::LatchedPolicies(ClientContext &context) {
	auto state = Get(context);
	return state ? state->GetPolicies() : nullptr;
}

optional_ptr<EnforcementContext> AccessPoliciesState::Enforcement(ClientContext &context) {
	auto state = Get(context);
	if (!state) {
		return nullptr;
	}
	if (!state->enforcement) {
		auto latched = state->GetPolicies();
		if (!latched || !latched->HasPolicies()) {
			return nullptr;
		}
		if (!BindWrappers::IsComplete()) {
			PolicyError::Refuse("every statement", "some table functions could not be guarded (too many distinct "
			                                       "table functions are registered)");
		}
		state->enforcement = make_uniq<EnforcementContext>(context, std::move(latched));
	}
	return state->enforcement.get();
}

void AccessPoliciesState::Latch(ClientContext &context, const Value &value) {
	lock_guard<mutex> guard(lock);
	if (policies) {
		// this covers SET, SET SESSION and RESET
		throw PermissionException("\"%s\" is already set for this connection and cannot be changed or reset",
		                          ACCESS_POLICIES_SETTING);
	}
	if (value.IsNull()) {
		// RESET of a setting that has no value: nothing to do
		return;
	}
	auto parsed = AccessPolicies::Parse(context, StringValue::Get(value));
	if (parsed->visible) {
		Visibility visibility(context, parsed->visible);
		VisibilityLookups::CheckSessionPath(context, visibility);
	}
	policies = std::move(parsed);
}

void AccessPoliciesState::StatementBegin(ClientContext &context) {
	enforcement.reset();
}

void AccessPoliciesState::QueryEnd() {
	enforcement.reset();
	pending_error.reset();
}

bool AccessPoliciesState::CanRequestRebind() {
	auto latched = GetPolicies();
	return latched && latched->visible;
}

RebindQueryInfo AccessPoliciesState::OnPlanningError(ClientContext &context, SQLStatement &statement,
                                                     ErrorData &error) {
	if (pending_error || error.Type() != ExceptionType::CATALOG) {
		// the rebind raised the pending error: it is final
		return RebindQueryInfo::DO_NOT_REBIND;
	}
	auto enforcement = Enforcement(context);
	if (!enforcement || !enforcement->visibility) {
		return RebindQueryInfo::DO_NOT_REBIND;
	}
	auto &visibility = *enforcement->visibility;
	// the names that were replaced before binding (ALTER ... IF EXISTS of a hidden entry)
	auto restored = VisibilityErrors::Restore(error, visibility.Replaced());
	auto rewritten = VisibilityErrors::BindWithoutHidden(context, visibility, statement).error;
	if (!rewritten) {
		rewritten = VisibilityErrors::Rewrite(context, visibility, statement, restored);
	}
	if (!rewritten && restored.RawMessage() != error.RawMessage()) {
		rewritten = std::move(restored);
	}
	if (!rewritten) {
		return RebindQueryInfo::DO_NOT_REBIND;
	}
	pending_error = make_uniq<ErrorData>(std::move(*rewritten));
	return RebindQueryInfo::ATTEMPT_TO_REBIND;
}

void AccessPoliciesState::ThrowPendingError(ClientContext &context) {
	auto state = Get(context);
	if (!state || !state->pending_error) {
		return;
	}
	auto pending = std::move(state->pending_error);
	pending->Throw();
}

RebindQueryInfo AccessPoliciesState::OnRebindPreparedStatement(ClientContext &context,
                                                               BindPreparedStatementCallbackInfo &info,
                                                               RebindQueryInfo current_rebind) {
	auto latched = GetPolicies();
	return latched && latched->HasPolicies() ? RebindQueryInfo::ATTEMPT_TO_REBIND : current_rebind;
}

void SetAccessPolicies(ClientContext &context, SetScope scope, Value &parameter) {
	if (scope == SetScope::GLOBAL) {
		throw PermissionException("\"%s\" can only be set for a connection (SET or SET SESSION), not with SET GLOBAL",
		                          ACCESS_POLICIES_SETTING);
	}
	AccessPoliciesState::GetOrCreate(context).Latch(context, parameter);
}

} // namespace duckdb
