# Extension updating
The extension builds against the DuckDB and DuckLake commits that the `duckdb` and `ducklake` submodules pin. Both
come from upstream ([duckdb/duckdb](https://github.com/duckdb/duckdb) at a release tag, and
[duckdb/ducklake](https://github.com/duckdb/ducklake)): keep it that way, the extension must not depend on a fork. To
move to newer versions:

- Bump the submodules: `./duckdb`, `./ducklake`, and `./extension-ci-tools` (to the branch that matches the DuckDB
  version).
- `.github/workflows/CI.yml` builds from the submodules, so it needs no change unless the vcpkg commit that
  extension-ci-tools uses changes (`VCPKG_COMMIT`).
- Build with warnings on: the statement and operator switches in `src/guards/statement_guard.cpp` list every
  `StatementType` and `LogicalOperatorType`, so a new one is flagged and has to be classified. So do the switches
  of `src/enforcement/statement_names.cpp`, which walks the names of every statement for `visible`: over
  `StatementType`, `ExpressionClass`, `TableReferenceType`, the `CatalogType` of what CREATE creates, `AlterType`
  and `AlterTableType` (a new one must be read for the names that DuckDB binds in it). `ReadSchemaName`
  (`hidden_lookups.cpp`) is the one switch over `SchemaNameForm`: every other place reads the name of a schema
  through what it returns. The kinds of entries that DROP, ALTER and COMMENT ON name are listed once
  (`StatementNames::IsEntryTarget`): `StatementGuard` refuses the statement for any other kind before it is bound
  (`CheckDropKind`, `CheckAlterKind`), so a new kind is refused until it is added there and its name is walked.
- Review the new scalar functions: `k_visibility_other_lookups.test` lists the ones that are not in
  `test/sql/setup/reviewed_scalar_functions.csv`. Scalar functions are allowed unless they have a rule, so read the
  source of each new one before adding it to the list. One that looks up a catalog entry on its own (with the
  context, or with a binder it creates, instead of the binder that binds it), reads a file or a setting, or returns
  anything else that isn't computed from its arguments needs a rule in `ScalarRules` (`src/guards/function_rules.cpp`),
  as `index_key` has. A function with a rule is checked before its `bind` callback and before its `resolve_types`
  callback, which DuckDB calls first (`FunctionBinder::BindScalarFunction`); if one looks things up in another
  callback (`bind_expression`, `bind_lambda`), wrap that one too (`src/enforcement/bind_wrappers.cpp`).

# API changes
The extension uses DuckDB's internal C++ API, which changes between versions without a change log. When a bump breaks
the build, the history of the header that changed and DuckDB's release notes usually show what replaced it.

# Behavior copied from DuckDB
With `visible`, a hidden object must fail exactly as a missing one, so a few errors and binding steps of DuckDB are
reproduced where the extension raises them itself. The errors and binding steps are in
`src/enforcement/upstream_compat.cpp`, each next to the DuckDB function it copies. After a bump, compare each with its
source:

| Copy | DuckDB source |
|------|---------------|
| `ErrorInfo` (the keys of an error's extra info) | `CatalogException::MissingEntry` (`catalog_exception.cpp`), `Exception::InitializeExtraInfo` (`exception.cpp`) |
| `CatalogTypeOfName` | `CatalogTypeToString` (`catalog_type.cpp`) |
| `MissingSchemaOfEntry` | `Catalog::LookupEntry` (`catalog.cpp`) |
| `NotACatalogOrSchema` | `DuckCatalog::CreateSchema` (`duck_catalog.cpp`) |
| `MissingSearchPath` | `CatalogSearchPath::Set` (`catalog_search_path.cpp`) |
| `MissingShowSetting` | `Binder::Bind(ShowRef)` (`bind_showref.cpp`) |
| `MissingCatalog` | `Catalog::GetCatalog` (`catalog.cpp`), DuckLake's `base_metadata_function.cpp` |
| `MissingEntry` | `CatalogException::MissingEntry` (`catalog_exception.cpp`) |
| `WithoutSuggestions` | `StringUtil::CandidatesErrorMessage` (`string_util.cpp`) |
| `ErrorPosition`, `ErrorLocation` | `Exception::SetQueryLocation` (`exception.cpp`) |
| `ViewSearchPath` | `Binder::BindView` (`bind_create.cpp`) |
| `DefaultValueSearchPath` | `Binder::CreateBinderWithSearchPath` (`binder.cpp`), which binds the default of a column |
| `BindTableDefinition` | `Binder::BindCreateTableInfo` (`bind_create_table.cpp`) |
| `BindAlterDefinition` | `DuckTableEntry::AddColumn`, `SetDefault`, `ChangeColumnType` (`duck_table_entry.cpp`): the alterations that bind a default or a conversion when they run. Check that no other does |
| `BindAtClause` | `Binder::BindAtClause` (`bind_basetableref.cpp`), which is private |
| `BuiltInTypeOid` | `DuckDBTypesFunction` (`duckdb_types.cpp`) |
| `LookupSequence` | `BindSequence` (`nextval.cpp`) |
| `FindOwner`, `MissingOwner` | `CatalogSet::AlterOwnership` (`catalog_set.cpp`) |

Other code follows how DuckDB resolves names, or relies on how it behaves. It is marked `Mirrors DuckDB` where it is
(`grep -rni "mirrors duckdb" src` lists it all), with the function it follows:

| Code | DuckDB source |
|------|---------------|
| `NameScope` (`statement_names.hpp`) | the binds of view, table and ALTER definitions, with search paths of their own (`Binder::BindCreateViewInfo`, `Binder::BindCreateTableInfo`, `DuckTableEntry`). The body of a macro is bound when the macro is created, as the session resolves names (`Binder::BindCreateFunctionInfo`, which keeps a macro whose body fails on a missing function, but not one whose lookups throw) |
| `NameWalker::Node`, `NodeFound`, `Ref` (`statement_names.cpp`) | `ParsedExpressionIterator::EnumerateQueryNodeChildren`, `EnumerateTableRefChildren` (`parsed_expression_iterator.cpp`): what a query node and a table reference hold. The switches are exhaustive: a new kind of node or reference breaks the build |
| `NameWalker::ctes`, `MayBeCTE` (`statement_names.cpp`) | `Binder::BindNode` (`bind_cte_node.cpp`), `Binder::Bind(BaseTableRef &)` (`bind_basetableref.cpp`): a CTE is in scope in the node that declares it, after its declaration, and a table without a schema is first looked up among the CTEs |
| `NameWalker::Arguments`, `ReplacementRef` (`statement_names.cpp`) | `Binder::BindTableFunction`, the binds of macros: the arguments of a call, and the SQL that `query()` parses, are bound within CTEs that the statement doesn't show (those of a macro's body, those of the caller) |
| `NameWalker::SelectList` (`statement_names.cpp`) | `BaseExpression::GetName`: the column of an expression without an alias is named with its text |
| `NameWalker::Macro` (`statement_names.cpp`) | `Binder::BindCreateFunctionInfo` (`bind_create.cpp`): the types and the defaults of the parameters of a macro are bound when it is created, as the session resolves names |
| `NameWalker::PivotEnum` (`statement_names.cpp`) | `Binder::BindPivot` (`bind_pivot.cpp`): the type of `PIVOT ... IN <type>` is looked up by its name, outside the lookups of the binder |
| `NameWalker::IndexTable` (`statement_names.cpp`) | `Binder::Bind(CreateStatement)` (`bind_create.cpp`) |
| `WrittenParts` (`hidden_lookups.cpp`) | `Binder::BindSchemaOrCatalog`, `Binder::BindTableName` |
| `CatalogsOfQualifier`, `DisambiguateQualifier` (`hidden_renames.cpp`) | `Binder::BindSchemaOrCatalog`, `Binder::ResolveCatalog` (`bind_create.cpp`): which names DuckDB finds ambiguous, what it makes of a qualifier that is a catalog only (`[catalog, <no schema>, name]`), and that it takes the first of two qualifiers or more for a catalog by its position |
| `SchemaNameForm` (`statement_names.hpp`), `ReadSchemaName`, `ImpliedCatalog`, `FindSchema` (`hidden_lookups.cpp`) | `Binder::ResolveCatalog` (`bind_create.cpp`), as `Binder::Bind(DropStatement)`, `Binder::BindCreateSchema` and `Binder::Bind(AlterStatement)` call it, and `Binder::BindDescribeTable` (`bind_showref.cpp`) for SHOW TABLES FROM: which part of the name of a schema is a catalog, when DuckDB checks it for ambiguity, the catalog of a name that has none, and whether its error writes the name as it is in the statement. `CreateSchemaInfo` and `AlterSchemaInfo` read the result (`SchemaCatalog`, `SchemaName`). `Catalog::LookupSchemaPath` fails on the first schema of a path that is missing |
| `BoundSchema`, `ResolveSchemaTarget` (`statement_guard.cpp`) | the names that those binds leave in `CreateSchemaInfo`, `AlterSchemaInfo` and `DropInfo` (`Binder::Bind(DropStatement)`, `bind_drop.cpp`): `[catalog, parents..., schema]` |
| `NameWalker::AlterTable` (`statement_names.cpp`) | `Binder::BindAlterTypes` (`bind_alter.cpp`), `DuckTableEntry::AlterEntry` and `AddConstraint` (`duck_table_entry.cpp`): the names of an ALTER TABLE that DuckDB binds. The others are not walked |
| `TYPE_ARGUMENT`, `SEQUENCE_ARGUMENT` (`function_rules.hpp`) | `make_type` (`type_functions.cpp`), `nextval`, `currval`, `setval` (`nextval.cpp`): the name is their first argument, a constant string |
| `FUNCTION_TYPES` (`hidden_lookups.cpp`) | the function lookups of `Catalog::GetEntry` |
| `MissingName`, `RestoreText` (`hidden_renames.cpp`) | `SQLIdentifier::ToString`, `KeywordHelper::WriteOptionallyQuoted`, `KeywordHelper::RequiresQuotes` (`keyword_helper.cpp`): which names DuckDB quotes in its messages, and how |
| `SchemaLookedUpWhenRun` (`visibility_guard.cpp`), `VisibleDDL::CheckCreateSchema` (`visible_ddl.cpp`) | `DuckCatalog::DropSchema`, `DuckCatalog::CreateSchemaInternal` (`duck_catalog.cpp`), `Catalog::Alter` (`catalog.cpp`): the schema of DROP SCHEMA and ALTER SCHEMA, and the parents of a new schema, are looked up when the statement runs. The first parent that is missing is `not a catalog or schema`, a deeper one a missing schema |
| `DefinitionSchema`, `HideDefinition`, `BindNewDefinition` (`visibility_guard.cpp`) | `Binder::Bind(CreateStatement &)`, `Binder::BindCreateViewInfo` (`bind_create.cpp`), `Binder::BindCreateTableInfo` (`bind_create_table.cpp`), `Binder::Bind(AlterStatement)` (`bind_alter.cpp`): which definitions DuckDB binds when it creates or alters, in which schema, and that it removes the catalog of a view from the names of its query first (`RemotePushdownOptimizer::StripCatalogName`). A view `WITH (defer_binding)` is not bound |
| `RestoreStored` (`visibility_guard.cpp`) | `Binder::Bind(CreateStatement &)`: the plan of CREATE VIEW and CREATE MACRO holds the statement's `CreateInfo`, which the catalog stores as it is |
| `StoredReference` (`hidden_names.cpp`) | DuckDB binds the query of a view and the body of a macro as they are stored, and locates an error where the name is in what it stored |
| `SCHEMA_CONTENT_TYPES` (`visible_ddl.cpp`) | `DuckSchemaEntry::GetCatalogSet` (`duck_schema_entry.cpp`): the sets of entries of a schema. DuckLake's `TryDropSchema` names what a schema holds too |
| `GivenOids` (`type_oids.cpp`) | `DuckDBTypesFunction` (`duckdb_types.cpp`): `duckdb_types()` is scanned on one thread |
| `OwnSetting::HideInShow` (`own_setting.cpp`) | `Binder::Bind(ShowRef)` (`bind_showref.cpp`) |
| `CallsTableMacroAt` (`hidden_names.cpp`) | `Binder::Bind(TableFunctionRef &)` (`bind_table_function.cpp`), which locates every error of a table macro's body on its call |
| `FailOnHiddenTypeString`, `TypeStrings::FailOnHiddenTypes` (`type_strings.cpp`) | `TransformStringToUnboundType`, `ParseLogicalTypeInternal` (`type_manager.cpp`): how a type string is parsed, then bound |
| `PathEntry`, `WithoutHiddenCatalog`, `DefaultSchemaOfCatalog`, `SessionPath::CheckReset` (`session_path.cpp`) | `CatalogSearchPath::Set` (`catalog_search_path.cpp`): a catalog that isn't attached is the outermost schema of an entry, and a name alone that no schema has is the default schema of the catalog of that name. `SchemaSetting::ResetLocal`, `SearchPathSetting::ResetLocal` (`custom_settings.cpp`) |
| `NameWalker::Alter`, COMMENT ON COLUMN (`statement_names.cpp`) | `SetColumnCommentInfo::TryResolveCatalogEntry` (`comment_on_column_info.cpp`) |

The `test/sql/k_visibility*.test` files compare each of these errors with the one DuckDB raises for a missing object: a
difference after a bump fails there.

## How DuckDB opens a path
The check of closed paths (`src/guards/path_guard.cpp`) has to read a path as DuckDB opens it. `PathReadings` takes
what `FileSystem::ExpandPath` gives (`file_system.cpp`: `~`, and the file URLs of `GetFileUrlOffset`) rather than
copying it, and `PathGuard::Check` expands a glob with `FileSystem::Glob`, the expansion that file functions use
(`LocalGlobResult` in `local_file_system.cpp`). After a bump, check that local paths are still opened through both: a
form of path that DuckDB expands somewhere else is a way around the check. `Normalize` treats a path with a scheme as
a local one too, unless `FileSystem::IsRemoteFile` knows the scheme, since DuckDB opens a scheme that no file system
handles as a relative path. The cases are in `test/sql/e_closed_path_aliases.test`.

## Lookups that DuckDB replaces
`visible` installs a lookup callback on the binder of each statement (`VisibilityGuard::HideEntries`, with
`Binder::SetCatalogLookupCallback`), which fails on a hidden entry as on a missing one. A few binds of DuckDB replace
that callback with their own, to record dependencies. Each is checked again some other way:

| DuckDB call | What checks it |
|-------------|----------------|
| `bind_create_table.cpp`, `Binder::BindCreateTableInfo` (both calls) | `HideDefinition` (`visibility_guard.cpp`) replaces the hidden names of the definition by missing ones before DuckDB binds it, as the search path of the definition resolves them (`HiddenNames::RenameDefinition`), so that DuckDB raises its own error for them, in its own order. It then binds the definition itself, with the hiding lookups, which fail on what the definition doesn't write (the query of a view that it reads) |
| `bind_create.cpp`, `Binder::BindView` | the same, for views |
| `duck_table_entry.cpp`, what ALTER TABLE binds when it runs | the same replacement; `VisibleDDL::CheckAlterDefinition` binds what it adds before the statement is planned, and raises the error of the missing name once the statement runs |
| `bind_create.cpp`, the bodies of macros (both calls, only with `enable_macro_dependencies`) | refused with that setting |
| `bind_create.cpp`, CREATE TRIGGER | triggers are refused |
| `bind_create.cpp`, CREATE TYPE | the names of its types resolve as the session's, so they were renamed before the bind |
| `index_binder.cpp`, `IndexBinder` | the same, for the expressions of an index |

After a bump, `grep -rn SetCatalogLookupCallback duckdb/src`: a new call needs a row here and a check. Until it has
one, `VisibilityGuard::PostBind` refuses a statement whose binder ended with a callback that isn't the extension's,
unless the statement is one of the compensated CREATEs.

## Binders without the lookups
DuckDB binds some expressions with a binder of its own, which never had the callback: the parameters of `EXECUTE`
(`Binder::Bind(ExecuteStatement)`), the arguments of a `PRAGMA` (`StatementPreprocessor::TryReparsePragma`, before the
statement is planned, so before any hook of the extension) and the expressions of an index (`IndexBinder`). The names
written in the statement were replaced before the bind, so only the names that functions read from strings are left:
each of these functions has a rule that checks the name itself, in the wrapper of its bind callback
(`FailOnHiddenSequence` in `visibility_rules.cpp` for `nextval`, `currval` and `setval`; the type strings below).
What a statement looks up when it runs, from names that the binder never resolved, has no hook: DuckDB lets an
extension rewrite the errors of planning only. The extension raises the error of the missing name itself, when the
statement is planned and would run (`BindState::Defer` in `visibility_guard.cpp`; EXPLAIN plans it without the error,
EXPLAIN ANALYZE runs it): the schema of DROP SCHEMA and ALTER SCHEMA (`DeferMissingSchema`), the parents of a new
schema (`VisibleDDL::CheckCreateSchema`), what ALTER TABLE binds (`VisibleDDL::CheckAlterDefinition`) and the owner
of `ALTER SEQUENCE ... OWNED BY` (`CheckOwner` in `visible_ddl.cpp`). After a bump, look for new ones:
`grep -rn "CreateBinder\|Catalog::GetEntry" duckdb/src/planner duckdb/src/catalog/catalog_set.cpp`.

## Type strings
DuckDB parses the types that functions take as strings (`TransformStringToLogicalType`) with a binder of its own,
without the lookups of the statement. `TypeStrings::WrapParsing` (`type_strings.cpp`) replaces `TypeManager::parse_function`, which
is private, through an explicit template instantiation (the one way C++ allows to name a private member): the build
breaks if DuckDB renames it or changes its type. If DuckDB stops parsing every type string through it, `grep -rn
"ParseLogicalType\|TransformStringToLogicalType" duckdb/src duckdb/extension` lists the callers, and the type-string
cases of `k_visibility_paths.test` fail.
