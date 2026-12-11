#include "session_state.hpp"

#include "duckdb/main/client_context.hpp"
#include "bind_wrappers.hpp"
#include "enforcement_context.hpp"
#include "policy_errors.hpp"
#include "session_path.hpp"

namespace duckdb {

static constexpr const char *STATE_KEY = "access_policies";

AccessPoliciesState::AccessPoliciesState() : policies(make_shared_ptr<AccessPolicies>()) {
}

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

shared_ptr<const AccessPolicies> AccessPoliciesState::CurrentPolicies(ClientContext &context) {
	auto state = Get(context);
	return state ? state->GetPolicies() : nullptr;
}

optional_ptr<EnforcementContext> AccessPoliciesState::Enforcement(ClientContext &context) {
	auto state = Get(context);
	if (!state) {
		return nullptr;
	}
	if (!state->enforcement) {
		auto current = state->GetPolicies();
		if (!current->HasPolicies()) {
			return nullptr;
		}
		if (!BindWrappers::IsComplete()) {
			PolicyError::Refuse("every statement", "some table functions could not be guarded (too many distinct "
			                                       "table functions are registered)");
		}
		state->enforcement = make_uniq<EnforcementContext>(context, std::move(current));
	}
	return state->enforcement.get();
}

[[noreturn]] static void RefuseLocked(const string &what) {
	throw PermissionException(
	    PolicyError::Format("%s is refused: the policies of this connection are locked (%s)", what, LOCK_SETTING));
}

void AccessPoliciesState::CheckUnlocked(ClientContext &context, const string &what) {
	auto state = Get(context);
	if (!state) {
		return;
	}
	lock_guard<mutex> guard(state->lock);
	if (state->locked) {
		RefuseLocked(what);
	}
}

void AccessPoliciesState::Change(const string &what, const std::function<void(AccessPolicies &policies)> &change) {
	lock_guard<mutex> guard(lock);
	if (locked) {
		RefuseLocked(what);
	}
	auto changed = make_shared_ptr<AccessPolicies>(*policies);
	change(*changed);
	policies = std::move(changed);
}

static void CheckNewName(const AccessPolicies &policies, const string &name) {
	if (policies.HasPolicy(name)) {
		PolicyError::InvalidPolicy(StringUtil::Format("a policy named \"%s\" already exists", name));
	}
}

void AccessPoliciesState::CreateMask(MaskPolicy mask) {
	Change("CREATE MASKING POLICY", [&](AccessPolicies &changed) {
		CheckNewName(changed, mask.name);
		changed.masks.push_back(std::move(mask));
	});
}

void AccessPoliciesState::CreateRowFilter(RowFilterPolicy filter) {
	Change("CREATE ROW FILTER POLICY", [&](AccessPolicies &changed) {
		CheckNewName(changed, filter.name);
		changed.row_filters.push_back(std::move(filter));
	});
}

template <class POLICY>
static bool Erase(vector<POLICY> &list, const string &name) {
	auto entry = std::find_if(list.begin(), list.end(),
	                          [&](const POLICY &policy) { return StringUtil::CIEquals(policy.name, name); });
	if (entry == list.end()) {
		return false;
	}
	list.erase(entry);
	return true;
}

void AccessPoliciesState::Drop(PolicyKind kind, const string &name, bool if_exists) {
	auto kind_name = kind == PolicyKind::MASK ? "MASKING POLICY" : "ROW FILTER POLICY";
	Change(StringUtil::Format("DROP %s", kind_name), [&](AccessPolicies &changed) {
		auto erased = kind == PolicyKind::MASK ? Erase(changed.masks, name) : Erase(changed.row_filters, name);
		if (!erased && !if_exists) {
			PolicyError::InvalidPolicy(
			    StringUtil::Format("there is no %s named \"%s\"", StringUtil::Lower(kind_name), name));
		}
	});
}

void AccessPoliciesState::SetVisible(ClientContext &context, const Value &value) {
	if (value.IsNull()) {
		// RESET: refused once the setting has a value, or the policies are locked
		Change("RESET access_policies", [&](AccessPolicies &changed) {
			if (changed.visible) {
				throw PermissionException("\"%s\" is already set for this connection and cannot be changed or reset",
				                          ACCESS_POLICIES_SETTING);
			}
		});
		return;
	}
	Change("SET access_policies", [&](AccessPolicies &changed) {
		if (changed.visible) {
			// this covers SET and SET SESSION
			throw PermissionException("\"%s\" is already set for this connection and cannot be changed or reset",
			                          ACCESS_POLICIES_SETTING);
		}
		auto visible = VisibleObjects::ParseSetting(StringValue::Get(value));
		Visibility visibility(context, visible);
		SessionPath::CheckSession(visibility);
		changed.visible = std::move(visible);
	});
}

void AccessPoliciesState::SetLock(const Value &value) {
	lock_guard<mutex> guard(lock);
	if (locked) {
		// this covers SET, SET SESSION and RESET
		throw PermissionException("\"%s\" is set for this connection and cannot be changed or reset", LOCK_SETTING);
	}
	locked = !value.IsNull() && BooleanValue::Get(value);
}

void AccessPoliciesState::StatementBegin(ClientContext &context) {
	enforcement.reset();
}

void AccessPoliciesState::QueryEnd() {
	enforcement.reset();
	pending_error.reset();
}

bool AccessPoliciesState::CanRequestRebind() {
	return GetPolicies()->visible != nullptr;
}

RebindQueryInfo AccessPoliciesState::OnPlanningError(ClientContext &context, SQLStatement &statement,
                                                     ErrorData &error) {
	if (pending_error) {
		// the rebind raised the pending error: it is final
		return RebindQueryInfo::DO_NOT_REBIND;
	}
	auto enforcement = Enforcement(context);
	if (!enforcement || !enforcement->visibility.Restricts()) {
		return RebindQueryInfo::DO_NOT_REBIND;
	}
	auto rewritten = enforcement->hidden_names.Rewrite(statement, error);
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
	return GetPolicies()->HasPolicies() ? RebindQueryInfo::ATTEMPT_TO_REBIND : current_rebind;
}

void SetAccessPolicies(ClientContext &context, SetScope scope, Value &parameter) {
	if (scope == SetScope::GLOBAL) {
		throw PermissionException("\"%s\" can only be set for a connection (SET or SET SESSION), not with SET GLOBAL",
		                          ACCESS_POLICIES_SETTING);
	}
	AccessPoliciesState::GetOrCreate(context).SetVisible(context, parameter);
}

void SetLockAccessPolicies(ClientContext &context, SetScope scope, Value &parameter) {
	if (scope == SetScope::GLOBAL) {
		throw PermissionException("\"%s\" can only be set for a connection (SET or SET SESSION), not with SET GLOBAL",
		                          LOCK_SETTING);
	}
	AccessPoliciesState::GetOrCreate(context).SetLock(parameter);
}

} // namespace duckdb
