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
  `StatementType` and `LogicalOperatorType`, so a new one is flagged and has to be classified. So does the switch
  of `src/enforcement/statement_names.cpp`, which walks the names of every statement for `visible`.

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
| `WithoutSuggestions` | `StringUtil::CandidatesErrorMessage` (`string_util.cpp`) |
| `ViewSearchPath` | `Binder::BindView` (`bind_create.cpp`) |
| `BindTableDefinition` | `Binder::BindCreateTableInfo` (`bind_create_table.cpp`) |
| `BindAlterDefinition` | `DuckTableEntry::AddColumn`, `SetDefault`, `ChangeColumnType` (`duck_table_entry.cpp`) |
| `BuiltInTypeOid` | `DuckDBTypesFunction` (`duckdb_types.cpp`) |

Other code follows how DuckDB resolves names. It is marked `Mirrors DuckDB` where it is, with the function it follows:

| Code | DuckDB source |
|------|---------------|
| `NameScope` (`statement_names.cpp`) | the binds of view, table and ALTER definitions, with search paths of their own |
| `NameWalker::IndexTable` (`statement_names.cpp`) | `Binder::Bind(CreateStatement)` (`bind_create.cpp`) |
| `WrittenParts` (`hidden_lookups.cpp`) | `Binder::BindSchemaOrCatalog`, `Binder::BindTableName` |
| `CatalogsOfQualifier`, `DisambiguateQualifier` (`hidden_names.cpp`) | `Binder::BindSchemaOrCatalog` (`bind_create.cpp`): which names it finds ambiguous, and what it makes of a qualifier that is a catalog only (`[catalog, <no schema>, name]`) |
| `HiddenLookups::FindSchema` (`hidden_lookups.cpp`) | `Binder::ResolveCatalog`: the first of several qualifiers is a catalog when one is attached under that name |
| `TypeStrings::FailOnHiddenTypes`, on a rewritten name (`type_strings.cpp`) | `ParseLogicalTypeInternal` (`type_manager.cpp`) |
| `TYPE_ARGUMENT`, `SEQUENCE_ARGUMENT` (`visibility_rules.cpp`) | `make_type` (`type_functions.cpp`), `nextval`, `currval`, `setval` (`nextval.cpp`): the name is their first argument, a constant string |
| `FUNCTION_TYPES` (`hidden_lookups.cpp`) | the function lookups of `Catalog::GetEntry` |
| `MissingName` (`hidden_names.cpp`) | `KeywordHelper::WriteOptionallyQuoted` |
| `DeferMissingSchema`, `CheckCreateSchema` (`visibility_guard.cpp`) | `DuckCatalog::DropSchema`, `DuckCatalog::CreateSchema` (`duck_catalog.cpp`) |
| `OwnSetting::HideInShow` (`own_setting.cpp`) | `Binder::Bind(ShowRef)` (`bind_showref.cpp`) |
| `CallsTableMacroAt` (`hidden_names.cpp`) | `Binder::Bind(TableFunctionRef &)` (`bind_table_function.cpp`), which locates every error of a table macro's body on its call |
| `FailOnHiddenTypes` (`type_strings.cpp`) | `TransformStringToUnboundType`, `ParseLogicalTypeInternal` (`type_manager.cpp`) |
| `PathEntry`, `CheckReset` (`visibility_guard.cpp`) | `CatalogSearchPath::Set`, `CatalogSearchPath::Reset` (`catalog_search_path.cpp`) |
| `NameWalker::Alter`, COMMENT ON COLUMN (`statement_names.cpp`) | `SetColumnCommentInfo::TryResolveCatalogEntry` (`comment_on_column_info.cpp`) |

The `test/sql/k_visibility*.test` files compare each of these errors with the one DuckDB raises for a missing object: a
difference after a bump fails there.

## Lookups that DuckDB replaces
`visible` installs a lookup callback on the binder of each statement (`Binder::SetCatalogLookupCallback`), which fails
on a hidden entry as on a missing one. A few binds of DuckDB replace that callback with their own, to record
dependencies. Each is checked again some other way:

| DuckDB call | What checks it |
|-------------|----------------|
| `bind_create_table.cpp`, `Binder::BindCreateTableInfo` (both calls) | `CheckCreate` (`visibility_guard.cpp`) binds the definition again with the hiding lookups |
| `bind_create.cpp`, `Binder::BindView` | the same, for views |
| `bind_create.cpp`, the bodies of macros (both calls, only with `enable_macro_dependencies`) | refused with that setting |
| `bind_create.cpp`, CREATE TRIGGER | triggers are refused |
| `bind_create.cpp`, CREATE TYPE | the names of its types resolve as the session's, so they were renamed before the bind |
| `index_binder.cpp`, `IndexBinder` | the same, for the expressions of an index |

After a bump, `grep -rn SetCatalogLookupCallback duckdb/src`: a new call needs a row here and a check. Until it has
one, `VisibilityGuard::PostBind` refuses a statement whose binder ended with a callback that isn't the extension's,
unless the statement is one of the compensated CREATEs.

## Type strings
DuckDB parses the types that functions take as strings (`TransformStringToLogicalType`) with a binder of its own,
without the lookups of the statement. `TypeStrings::WrapParsing` (`type_strings.cpp`) replaces `TypeManager::parse_function`, which
is private, through an explicit template instantiation (the one way C++ allows to name a private member): the build
breaks if DuckDB renames it or changes its type. If DuckDB stops parsing every type string through it, `grep -rn
"ParseLogicalType\|TransformStringToLogicalType" duckdb/src duckdb/extension` lists the callers, and the type-string
cases of `k_visibility_paths.test` fail.
