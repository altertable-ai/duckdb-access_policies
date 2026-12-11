//===----------------------------------------------------------------------===//
//                         access_policies
//
// policy_errors.hpp
//
// The errors of the extension, in one place, so that every message has the same form: refusals, invalid settings,
// failures to apply a policy, and the other errors of enforcement.
//===----------------------------------------------------------------------===//

#pragma once

#include "duckdb.hpp"
#include "duckdb/common/string_util.hpp"

namespace duckdb {

static constexpr const char *ACCESS_POLICIES_SETTING = "access_policies";

struct PolicyError {
	//! The message of an error of enforcement: "access_policies: <message>"
	template <typename... ARGS>
	static string Format(const string &format, const ARGS &...params) {
		return StringUtil::Format("%s: %s", ACCESS_POLICIES_SETTING, StringUtil::Format(format, params...));
	}
	//! Refuses something a connection with policies may not do
	[[noreturn]] static void Refuse(const string &what, const string &reason);
	//! Rejects the value of the access_policies setting
	[[noreturn]] static void InvalidSetting(const string &message);
	//! Rethrows an error from binding the SQL of a policy, naming what it was applied to (`mask "m" to column t.c`).
	//! Refusals and interruptions are rethrown as they are. Call it from a catch block
	[[noreturn]] static void RethrowBind(std::exception &ex, const string &what);
	//! Whether an error must reach the user as it is, wherever it is raised: an interruption, an exhausted memory, an
	//! internal error (which invalidates the transaction), or a fatal one (which invalidates the database)
	static bool IsUnrecoverable(const ErrorData &error);
	//! Runs `run`, and returns the error it raised: one that HasError() is false of when it raised none. An
	//! unrecoverable error is not caught
	template <class RUN>
	static ErrorData Catch(RUN &&run) {
		try {
			run();
		} catch (std::exception &ex) {
			ErrorData error(ex);
			if (IsUnrecoverable(error)) {
				throw;
			}
			return error;
		}
		return ErrorData();
	}
	//! Policy names for messages: "a", "b"
	static string Names(const vector<string> &names);
	//! A table by its full name for messages: catalog.schema.table
	static string TableName(TableCatalogEntry &table);
};

} // namespace duckdb
