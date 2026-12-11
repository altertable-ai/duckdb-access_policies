#include "visibility_guard.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/parser/parsed_data/alter_info.hpp"
#include "duckdb/parser/parsed_data/alter_table_info.hpp"
#include "duckdb/parser/parsed_data/create_table_info.hpp"
#include "duckdb/parser/parsed_data/create_view_info.hpp"
#include "duckdb/parser/parsed_data/drop_info.hpp"
#include "duckdb/parser/statement/alter_statement.hpp"
#include "duckdb/parser/statement/create_statement.hpp"
#include "duckdb/parser/statement/drop_statement.hpp"
#include "duckdb/parser/statement/explain_statement.hpp"
#include "duckdb/planner/binder.hpp"
#include "duckdb/planner/logical_operator.hpp"
#include "duckdb/planner/operator/logical_explain.hpp"
#include "enforcement_context.hpp"
#include "hidden_lookups.hpp"
#include "policy_errors.hpp"
#include "session_state.hpp"
#include "upstream_compat.hpp"

namespace duckdb {

namespace {

//! The statement that is bound: an EXPLAIN binds the statement it explains
SQLStatement &EffectiveStatement(SQLStatement &statement) {
	return statement.type == StatementType::EXPLAIN_STATEMENT ? *statement.Cast<ExplainStatement>().stmt : statement;
}

//! Mirrors DuckDB (DuckCatalog::DropSchema, duck_catalog.cpp; Catalog::Alter, catalog.cpp): for a statement that names
//! a schema that DuckDB looks up only when it runs it (DROP SCHEMA, ALTER SCHEMA), what a missing schema does to it
optional<OnEntryNotFound> SchemaLookedUpWhenRun(SQLStatement &statement) {
	if (statement.type == StatementType::DROP_STATEMENT) {
		auto &info = *statement.Cast<DropStatement>().info;
		if (info.type == CatalogType::SCHEMA_ENTRY) {
			return info.if_not_found;
		}
	} else if (statement.type == StatementType::ALTER_STATEMENT) {
		auto &info = *statement.Cast<AlterStatement>().info;
		if (info.type == AlterType::ALTER_SCHEMA) {
			return info.if_not_found;
		}
	}
	return optional<OnEntryNotFound>();
}

//! The error of the missing schema of a statement that looks its schema up only when it runs, when a hidden one was
//! replaced in it
void DeferMissingSchema(VisibilityGuard::BindState &state, SQLStatement &statement) {
	auto if_not_found = SchemaLookedUpWhenRun(statement);
	if (!if_not_found || *if_not_found != OnEntryNotFound::THROW_EXCEPTION || state.renamed.renamed.empty()) {
		return;
	}
	// the statement names one schema: the hidden part of its name is the name of the missing schema (DuckDB takes an
	// unknown catalog for a schema)
	auto &hidden = state.renamed.renamed.front().second;
	state.Defer(ErrorData(UpstreamCompat::MissingEntry(CatalogType::SCHEMA_ENTRY, Identifier(hidden))));
}

//! Mirrors DuckDB (Binder::BindCreateViewInfo, bind_create.cpp; Binder::BindCreateTableInfo, bind_create_table.cpp):
//! binds the definition of a new view or table as DuckDB binds it when it creates it, in its schema. The query of
//! CREATE TABLE ... AS is bound as the statement, and a view WITH (defer_binding) is not bound
void BindNewDefinition(Binder &binder, const CreateInfo &info) {
	bool is_view = info.type == CatalogType::VIEW_ENTRY;
	bool is_table = info.type == CatalogType::TABLE_ENTRY && !info.Cast<CreateTableInfo>().query;
	if (!is_table && (!is_view || info.Cast<CreateViewInfo>().binding_mode == CreateViewBindingMode::SKIP_BINDING)) {
		return;
	}
	auto definition = info.Copy();
	auto &schema = binder.BindSchema(*definition);
	if (is_view) {
		binder.SetCanContainNulls(true);
		binder.EntryRetriever().SetSearchPath(UpstreamCompat::ViewSearchPath(schema));
		SQLStatement &query = *definition->Cast<CreateViewInfo>().query;
		binder.Bind(query);
	} else {
		UpstreamCompat::BindTableDefinition(binder, schema, definition->Cast<CreateTableInfo>());
	}
}

//! Mirrors DuckDB (Binder::Bind(AlterStatement &), bind_alter.cpp): binds what ALTER TABLE adds to the definition of
//! the table it names, if there is one
void BindAlteredDefinition(Binder &binder, const AlterInfo &info) {
	if (info.type != AlterType::ALTER_TABLE) {
		return;
	}
	auto name = info.GetQualifiedName();
	Binder::BindSchemaOrCatalog(binder.context, name);
	auto entry = Catalog::GetEntry(binder.context, EntryLookupInfo(CatalogType::TABLE_ENTRY, name),
	                               OnEntryNotFound::RETURN_NULL);
	if (entry && entry->type == CatalogType::TABLE_ENTRY) {
		UpstreamCompat::BindAlterDefinition(binder, entry->Cast<TableCatalogEntry>(), info.Cast<AlterTableInfo>());
	}
}

//! DuckDB binds a definition (of a new view or table, or what ALTER TABLE adds to one) with lookups of its own, which
//! find what is hidden. It is bound first with the lookups that hide entries: the first hidden name that fails (they
//! found its entry, or it names a missing entry of a hidden schema) is replaced by a missing one in the statement,
//! which DuckDB then fails on where it fails on a missing name (once it runs, for what ALTER TABLE binds then:
//! VisibleDDL::CheckAlter raises that error). Any other error is DuckDB's to raise
void HideDefinition(EnforcementContext &enforcement, SQLStatement &statement) {
	bool creates = statement.type == StatementType::CREATE_STATEMENT;
	if (!creates && statement.type != StatementType::ALTER_STATEMENT) {
		return;
	}
	auto &context = enforcement.context;
	auto binder = Binder::CreateBinder(context);
	VisibilityGuard::HideEntries(*binder, context);
	auto error = PolicyError::Catch([&]() {
		if (creates) {
			BindNewDefinition(*binder, *statement.Cast<CreateStatement>().info);
		} else {
			BindAlteredDefinition(*binder, *statement.Cast<AlterStatement>().info);
		}
	});
	if (error.HasError() && !enforcement.hidden_names.RenameHidden(statement, error) && creates &&
	    HiddenLookups::IsHiddenEntryError(error)) {
		// not a name of the statement (in the body of a view that the definition reads), which DuckDB would bind
		error.Throw();
	}
}

//! The binds where DuckDB replaces the lookups of the statement's binder with its own, and what hides entries there:
//! the definition of a table, whose hidden names PreBind replaced (HideDefinition); the types of CREATE TYPE and the
//! expressions of an index, whose names all resolve as the session resolves them, so PreBind replaced the hidden ones.
//! The bodies of macros only with enable_macro_dependencies, which VisibleDDL::CheckCreate refuses. docs/UPDATING.md
//! lists DuckDB's SetCatalogLookupCallback calls
bool ReplacesLookups(LogicalOperator &op) {
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_CREATE_TABLE:
	case LogicalOperatorType::LOGICAL_CREATE_TYPE:
	case LogicalOperatorType::LOGICAL_CREATE_INDEX:
		return true;
	default:
		return false;
	}
}

//! Whether the lookups that HideEntries returned `token` for are still those of the binder
bool HidesEntries(Binder &binder, const HidingLookupToken &token) {
	// a copy of the binder's callback holds one more reference to the token only if it is the one HideEntries set (no
	// RTTI needed, which DuckDB may be built without)
	auto references = token.use_count();
	auto callback = binder.EntryRetriever().GetCallback();
	return token.use_count() > references;
}

//! Whether the entry is a table that a reference of the statement being bound reads AT a snapshot where it is not
//! visible for what it is now (RenamedStatement::hidden_at_snapshot): a table of that name that is not the one the
//! transaction reads by it
bool HiddenAtSnapshot(EnforcementContext &enforcement, CatalogEntry &entry) {
	auto &names = enforcement.bind_state.renamed.hidden_at_snapshot;
	if (entry.type != CatalogType::TABLE_ENTRY || !names.count(StringUtil::Lower(entry.name.GetIdentifierName()))) {
		return false;
	}
	auto current =
	    Catalog::GetEntry(enforcement.context,
	                      EntryLookupInfo(CatalogType::TABLE_ENTRY, entry.ParentSchema().GetQualifiedName(entry.name)),
	                      OnEntryNotFound::RETURN_NULL);
	return current.get() != &entry;
}

} // namespace

namespace VisibilityGuard {

HidingLookupToken HideEntries(Binder &binder, ClientContext &context) {
	auto token = make_shared_ptr<const bool>(true);
	binder.SetCatalogLookupCallback([&context, token](CatalogEntry &entry) {
		// the statement being planned is looked up on every use, as the binder that holds the lookups may outlive a
		// statement (a prepared statement)
		auto enforcement = AccessPoliciesState::Enforcement(context);
		if (!enforcement) {
			// fails the statement, and only it: an internal error would invalidate its transaction
			throw PermissionException("access_policies: a name is looked up outside of the statement being planned");
		}
		if (!enforcement->visibility.IsVisible(entry) || HiddenAtSnapshot(*enforcement, entry)) {
			throw HiddenLookups::HiddenEntryError(enforcement->visibility, entry);
		}
	});
	return token;
}

void PreBind(EnforcementContext &enforcement, Binder &binder, SQLStatement &statement) {
	if (!enforcement.visibility.Restricts()) {
		return;
	}
	enforcement.bind_state = BindState();
	auto &state = enforcement.bind_state;
	state.lookups = HideEntries(binder, enforcement.context);
	if (statement.type == StatementType::PREPARE_STATEMENT) {
		// DuckDB keeps the prepared statement as written, to plan it again: its names are replaced when it is planned
		return;
	}
	state.renamed = enforcement.hidden_names.Rename(statement);
	auto &bound = EffectiveStatement(statement);
	HideDefinition(enforcement, bound);
	DeferMissingSchema(state, bound);
}

void PostBind(EnforcementContext &enforcement, Binder &binder, LogicalOperator &root) {
	if (!enforcement.visibility.Restricts()) {
		return;
	}
	auto &state = enforcement.bind_state;
	bool explained = root.type == LogicalOperatorType::LOGICAL_EXPLAIN;
	auto &bound = explained ? *root.children[0] : root;
	if (state.lookups && !HidesEntries(binder, state.lookups) && !ReplacesLookups(bound)) {
		// a bind of DuckDB that this extension doesn't know replaced the lookups that hide entries
		PolicyError::Refuse("the statement", "DuckDB bound it with lookups that don't hide what is not visible");
	}
	bool runs = !explained || root.Cast<LogicalExplain>().explain_type == ExplainType::EXPLAIN_ANALYZE;
	if (state.deferred_error && runs) {
		auto error = std::move(state.deferred_error);
		error->Throw();
	}
}

} // namespace VisibilityGuard

} // namespace duckdb
