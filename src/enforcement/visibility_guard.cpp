#include "visibility_guard.hpp"

#include "duckdb/catalog/catalog.hpp"
#include "duckdb/catalog/catalog_entry/schema_catalog_entry.hpp"
#include "duckdb/catalog/catalog_entry/table_catalog_entry.hpp"
#include "duckdb/optimizer/remote_pushdown_optimizer.hpp"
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
#include "duckdb/planner/operator/logical_create.hpp"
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
	auto &hidden = state.renamed.replaced_schema;
	if (!if_not_found || *if_not_found != OnEntryNotFound::THROW_EXCEPTION || !hidden) {
		return;
	}
	// the hidden part of the name of the schema is the name of the missing schema (DuckDB takes an unknown catalog
	// for a schema)
	state.Defer(ErrorData(UpstreamCompat::MissingEntry(CatalogType::SCHEMA_ENTRY, Identifier(*hidden))));
}

//! Mirrors DuckDB (Binder::Bind(CreateStatement &), bind_create.cpp; Binder::Bind(AlterStatement &), bind_alter.cpp):
//! the schema that DuckDB resolves the names of a definition in, that of the new view or table, or of the table that
//! ALTER TABLE alters. Nothing for another statement (the query of CREATE TABLE ... AS is bound as the statement), or
//! when the table is missing. Raises DuckDB's error for a missing schema
optional_ptr<SchemaCatalogEntry> DefinitionSchema(Binder &binder, SQLStatement &statement) {
	if (statement.type == StatementType::CREATE_STATEMENT) {
		auto &info = *statement.Cast<CreateStatement>().info;
		bool defines_table = info.type == CatalogType::TABLE_ENTRY && !info.Cast<CreateTableInfo>().query;
		if (info.type != CatalogType::VIEW_ENTRY && !defines_table) {
			return nullptr;
		}
		auto target = info.Copy();
		return binder.BindSchema(*target);
	}
	if (statement.type == StatementType::ALTER_STATEMENT) {
		auto &info = *statement.Cast<AlterStatement>().info;
		if (info.type != AlterType::ALTER_TABLE) {
			return nullptr;
		}
		auto name = info.GetQualifiedName();
		Binder::BindSchemaOrCatalog(binder.context, name);
		auto entry = Catalog::GetEntry(binder.context, EntryLookupInfo(CatalogType::TABLE_ENTRY, name),
		                               OnEntryNotFound::RETURN_NULL);
		if (entry && entry->type == CatalogType::TABLE_ENTRY) {
			return entry->ParentSchema();
		}
	}
	return nullptr;
}

//! Mirrors DuckDB (Binder::BindCreateViewInfo, bind_create.cpp; Binder::BindCreateTableInfo, bind_create_table.cpp):
//! binds the definition of a new view or table as DuckDB binds it when it creates it. A view that DuckDB doesn't bind
//! is not bound: one WITH (defer_binding), or that exists already and is not replaced
void BindNewDefinition(Binder &binder, SchemaCatalogEntry &schema, const CreateInfo &info) {
	if (info.type == CatalogType::TABLE_ENTRY) {
		UpstreamCompat::BindTableDefinition(binder, schema, info.Cast<CreateTableInfo>());
		return;
	}
	auto &view = info.Cast<CreateViewInfo>();
	if (view.binding_mode == CreateViewBindingMode::SKIP_BINDING) {
		return;
	}
	if (view.on_conflict == OnCreateConflict::IGNORE_ON_CONFLICT) {
		CatalogTransaction transaction(schema.ParentCatalog(), binder.context);
		auto existing = schema.GetEntry(transaction, CatalogType::VIEW_ENTRY, view.GetViewName());
		if (existing && existing->type == CatalogType::VIEW_ENTRY) {
			return;
		}
	}
	binder.SetCanContainNulls(true);
	auto query = view.query->Copy();
	// DuckDB binds the query without the names of the view's own catalog, those that HideDefinition wrote included
	RemotePushdownOptimizer::StripCatalogName(*query, schema.ParentCatalog().GetName());
	binder.Bind(*query);
}

//! DuckDB binds a definition (of a new view or table, or what ALTER TABLE adds to one) in the schema of what it
//! defines, with a search path and lookups of its own, which find what is hidden. So its hidden names are replaced as
//! that search path resolves them, and DuckDB fails on them where it fails on missing names (once it runs, for what
//! ALTER TABLE binds then: VisibleDDL::CheckAlter raises that error). The definition of a new view or table is then
//! bound with the lookups that hide entries: they fail on what the statement doesn't write (the body of a view that
//! the definition reads), which DuckDB would bind. Any other error is DuckDB's to raise
void HideDefinition(EnforcementContext &enforcement, SQLStatement &statement, RenamedStatement &renamed) {
	auto &context = enforcement.context;
	auto binder = Binder::CreateBinder(context);
	optional_ptr<SchemaCatalogEntry> schema;
	PolicyError::Catch([&]() { schema = DefinitionSchema(*binder, statement); });
	if (!schema) {
		return;
	}
	bool creates = statement.type == StatementType::CREATE_STATEMENT;
	bool is_view = creates && statement.Cast<CreateStatement>().info->type == CatalogType::VIEW_ENTRY;
	CatalogEntryRetriever definition(context);
	if (is_view) {
		auto &view = statement.Cast<CreateStatement>().info->Cast<CreateViewInfo>();
		// as DuckDB does before it binds or stores the query (Binder::BindCreateViewInfo): the names of the view's
		// own catalog resolve as those without a catalog
		RemotePushdownOptimizer::StripCatalogName(*view.query, schema->ParentCatalog().GetName());
		definition.SetSearchPath(UpstreamCompat::ViewSearchPath(*schema));
		binder->EntryRetriever().SetSearchPath(UpstreamCompat::ViewSearchPath(*schema));
	} else {
		definition.SetSearchPath(UpstreamCompat::DefaultValueSearchPath(*schema));
	}
	enforcement.hidden_names.RenameDefinition(statement, definition, renamed);
	if (!creates) {
		return;
	}
	VisibilityGuard::HideEntries(*binder, context);
	auto error =
	    PolicyError::Catch([&]() { BindNewDefinition(*binder, *schema, *statement.Cast<CreateStatement>().info); });
	if (error.HasError() && HiddenLookups::IsHiddenEntryError(error)) {
		error.Throw();
	}
}

//! Writes the hidden names back into what the statement stores as it is written: DuckDB bound nothing that failed on
//! the names that replaced them (a view WITH (defer_binding), a CTE that the view doesn't read, the body of a macro
//! whose parameters have no type)
void RestoreStored(EnforcementContext &enforcement, LogicalOperator &op) {
	switch (op.type) {
	case LogicalOperatorType::LOGICAL_CREATE_VIEW:
	case LogicalOperatorType::LOGICAL_CREATE_MACRO:
		enforcement.hidden_names.RestoreStored(*op.Cast<LogicalCreate>().info);
		break;
	default:
		// stores nothing as it is written, or nothing that DuckDB doesn't bind
		break;
	}
}

//! The binds where DuckDB replaces the lookups of the statement's binder with its own, and what hides entries there:
//! the definition of a table, and the types of CREATE TYPE and the expressions of an index, whose hidden names
//! PreBind replaced.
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
	auto &bound = EffectiveStatement(statement);
	state.renamed = enforcement.hidden_names.Rename(bound);
	HideDefinition(enforcement, bound, state.renamed);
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
	RestoreStored(enforcement, bound);
	bool runs = !explained || root.Cast<LogicalExplain>().explain_type == ExplainType::EXPLAIN_ANALYZE;
	if (state.deferred_error && runs) {
		auto error = std::move(state.deferred_error);
		error->Throw();
	}
}

} // namespace VisibilityGuard

} // namespace duckdb
