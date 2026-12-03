#include "policy_errors.hpp"

#include "duckdb/common/error_data.hpp"

namespace duckdb {

void PolicyError::Refuse(const string &what, const string &reason) {
	throw PermissionException(Format("%s is refused while policies are set: %s", what, reason));
}

void PolicyError::InvalidSetting(const string &message) {
	throw InvalidInputException("Invalid value for \"%s\": %s", ACCESS_POLICIES_SETTING, message);
}

void PolicyError::RethrowBind(std::exception &ex, const string &what) {
	ErrorData error(ex);
	if (error.Type() == ExceptionType::PERMISSION || error.Type() == ExceptionType::INTERRUPT) {
		throw;
	}
	throw BinderException(Format("cannot apply %s: %s", what, error.RawMessage()));
}

string PolicyError::Names(const vector<string> &names) {
	vector<string> quoted;
	for (auto &name : names) {
		quoted.push_back("\"" + name + "\"");
	}
	return StringUtil::Join(quoted, ", ");
}

} // namespace duckdb
