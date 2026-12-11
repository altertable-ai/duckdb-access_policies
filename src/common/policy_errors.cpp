#include "policy_errors.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/common/error_data.hpp"

namespace duckdb {

void PolicyError::Refuse(const string &what, const string &reason) {
	throw PermissionException(Format("%s is refused while policies are set: %s", what, reason));
}

void PolicyError::InvalidPolicy(const string &message) {
	throw InvalidInputException(Format("%s", message));
}

void PolicyError::InvalidSetting(const string &message) {
	throw InvalidInputException("Invalid value for \"%s\": %s", ACCESS_POLICIES_SETTING, message);
}

bool PolicyError::IsUnrecoverable(const ErrorData &error) {
	switch (error.Type()) {
	case ExceptionType::INTERRUPT:
	case ExceptionType::OUT_OF_MEMORY:
	case ExceptionType::FATAL:
	case ExceptionType::INTERNAL:
		return true;
	default:
		return false;
	}
}

void PolicyError::RethrowBind(std::exception &ex, const string &what) {
	ErrorData error(ex);
	if (error.Type() == ExceptionType::PERMISSION || IsUnrecoverable(error)) {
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

string PolicyError::TableName(TableCatalogEntry &table) {
	return StringUtil::Join(vector<string> {table.ParentCatalog().GetName().GetIdentifierName(),
	                                        table.ParentSchema().name.GetIdentifierName(),
	                                        table.name.GetIdentifierName()},
	                        ".");
}

} // namespace duckdb
