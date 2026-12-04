#include "policy_catalog.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/aggregate_function_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/scalar_function_catalog_entry.hpp"
#include "duckdb/common/case_insensitive_map.hpp"
#include "duckdb/planner/binder.hpp"
#include "policy_errors.hpp"

namespace duckdb {

namespace {

//! How a built-in function departs from the rule that a policy can only call consistent functions
enum class Departure : uint8_t {
	//! Its value depends on the session, in a way the user of the connection cannot change: the policy functions, and
	//! date and time functions, which depend on the time of the query and on TimeZone and Calendar (settings that a
	//! connection with policies cannot change)
	SESSION_OK,
	//! It is volatile because it throws, not because its value changes
	VOLATILE_OK,
	//! It is consistent, but reads what the policy should not
	REFUSED
};

struct FunctionException {
	Departure departure;
	const char *reason;
};

const case_insensitive_map_t<FunctionException> &Exceptions() {
	static const FunctionException SESSION_OK {Departure::SESSION_OK, nullptr};
	static const case_insensitive_map_t<FunctionException> exceptions {
	    {"error", {Departure::VOLATILE_OK, nullptr}},
	    {"getenv", {Departure::REFUSED, "it reads the environment of the process"}},
	    {"+", SESSION_OK},
	    {"-", SESSION_OK},
	    {"access_policies_attribute", SESSION_OK},
	    {"access_policies_principal", SESSION_OK},
	    {"age", SESSION_OK},
	    {"century", SESSION_OK},
	    {"current_date", SESSION_OK},
	    {"current_localtime", SESSION_OK},
	    {"current_localtimestamp", SESSION_OK},
	    {"date_diff", SESSION_OK},
	    {"date_part", SESSION_OK},
	    {"date_sub", SESSION_OK},
	    {"date_trunc", SESSION_OK},
	    {"datediff", SESSION_OK},
	    {"datepart", SESSION_OK},
	    {"datesub", SESSION_OK},
	    {"datetrunc", SESSION_OK},
	    {"day", SESSION_OK},
	    {"dayname", SESSION_OK},
	    {"dayofmonth", SESSION_OK},
	    {"dayofweek", SESSION_OK},
	    {"dayofyear", SESSION_OK},
	    {"decade", SESSION_OK},
	    {"era", SESSION_OK},
	    {"generate_series", SESSION_OK},
	    {"get_current_time", SESSION_OK},
	    {"get_current_timestamp", SESSION_OK},
	    {"hour", SESSION_OK},
	    {"isodow", SESSION_OK},
	    {"isoyear", SESSION_OK},
	    {"julian", SESSION_OK},
	    {"last_day", SESSION_OK},
	    {"make_timestamptz", SESSION_OK},
	    {"microsecond", SESSION_OK},
	    {"millennium", SESSION_OK},
	    {"millisecond", SESSION_OK},
	    {"minute", SESSION_OK},
	    {"month", SESSION_OK},
	    {"monthname", SESSION_OK},
	    {"now", SESSION_OK},
	    {"quarter", SESSION_OK},
	    {"range", SESSION_OK},
	    {"second", SESSION_OK},
	    {"strftime", SESSION_OK},
	    {"time_bucket", SESSION_OK},
	    {"timezone", SESSION_OK},
	    {"timezone_hour", SESSION_OK},
	    {"timezone_minute", SESSION_OK},
	    {"today", SESSION_OK},
	    {"transaction_timestamp", SESSION_OK},
	    {"week", SESSION_OK},
	    {"weekday", SESSION_OK},
	    {"weekofyear", SESSION_OK},
	    {"year", SESSION_OK},
	    {"yearweek", SESSION_OK},
	};
	return exceptions;
}

//! Why a policy may not call a function with this stability, or nothing when it may
optional<string> StabilityRefusal(const string &name, FunctionStability stability,
                                  optional_ptr<const FunctionException> exception) {
	auto allowed = [&](Departure kind) {
		return exception && exception->departure == kind;
	};
	switch (stability) {
	case FunctionStability::CONSISTENT:
		return nullopt;
	case FunctionStability::VOLATILE:
		if (allowed(Departure::VOLATILE_OK)) {
			return nullopt;
		}
		return StringUtil::Format("cannot call %s: its value can change from one call to the next", name);
	case FunctionStability::CONSISTENT_WITHIN_QUERY:
		if (allowed(Departure::SESSION_OK)) {
			return nullopt;
		}
		return StringUtil::Format("cannot call %s: its value depends on the session", name);
	}
	return StringUtil::Format("cannot call %s: its stability is unknown", name);
}

template <class FUNCTION_SET>
optional<string> OverloadsRefusal(const string &name, const FUNCTION_SET &set,
                                  optional_ptr<const FunctionException> exception) {
	for (auto &function : set.functions) {
		auto refusal = StabilityRefusal(name, function->GetStability(), exception);
		if (refusal) {
			return refusal;
		}
	}
	return nullopt;
}

} // namespace

optional<string> PolicyCatalog::Refusal(CatalogEntry &entry) {
	if (entry.type == CatalogType::TABLE_ENTRY) {
		// a policy names its tables in full, and they get their own policies
		return nullopt;
	}
	// every other entry that a binder looks up belongs to a schema
	auto name = entry.name.GetIdentifierName();
	auto &catalog = entry.ParentCatalog();
	auto full_name = StringUtil::Format("%s.%s.%s", catalog.GetName().GetIdentifierName(),
	                                    entry.ParentSchema().name.GetIdentifierName(), name);
	if (entry.type == CatalogType::VIEW_ENTRY) {
		// a view resolves the names in its body through the session (temporary tables, the search path)
		return StringUtil::Format("can only read tables, not view %s", full_name);
	}
	if (!catalog.IsSystemCatalog()) {
		return StringUtil::Format("can only use built-in functions and types, not %s", full_name);
	}
	optional_ptr<const FunctionException> exception;
	auto found = Exceptions().find(name);
	if (found != Exceptions().end()) {
		exception = &found->second;
		if (exception->departure == Departure::REFUSED) {
			return StringUtil::Format("cannot call %s: %s", name, exception->reason);
		}
	}
	switch (entry.type) {
	case CatalogType::SCALAR_FUNCTION_ENTRY:
		return OverloadsRefusal(name, entry.Cast<ScalarFunctionCatalogEntry>().functions, exception);
	case CatalogType::AGGREGATE_FUNCTION_ENTRY:
		return OverloadsRefusal(name, entry.Cast<AggregateFunctionCatalogEntry>().functions, exception);
	case CatalogType::MACRO_ENTRY:
	case CatalogType::WINDOW_FUNCTION_ENTRY:
	case CatalogType::TYPE_ENTRY:
	case CatalogType::COLLATION_ENTRY:
		// the entries that macro bodies use are checked as they are bound; window functions, types and collations
		// compute from their input only
		return nullopt;
	default:
		return StringUtil::Format("cannot use %s", full_name);
	}
}

void PolicyCatalog::Restrict(Binder &binder, const string &policy) {
	// shared, so that copying the callback cannot throw
	auto name = make_shared_ptr<const string>(policy);
	binder.SetCatalogLookupCallback([name](CatalogEntry &entry) {
		auto refusal = Refusal(entry);
		if (refusal) {
			throw PermissionException(PolicyError::Format("%s %s", *name, *refusal));
		}
	});
}

} // namespace duckdb
