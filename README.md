# access_policies

A DuckDB extension that enforces column masks and row filters on the connections of a host that runs untrusted SQL, one connection per
principal. The host decides which policies apply to the principal and sets them on the connection; the extension
enforces them. It knows nothing about users, roles or where policies come from.

Policies select columns and tables through tags stored in the metadata of
[DuckLake](https://github.com/altertable-ai/ducklake) catalogs, or by name in any catalog:

```sql
LOAD access_policies;

SET access_policies = $${
  "principal": "svc_mcp",
  "attributes": {"country": "FR", "team": "growth"},
  "masks": [
    {"name": "pii", "tag": {"name": "pii", "value": "true"},
     "by_type": {"VARCHAR": "'PII_MASKED'", "JSON": "'\"PII_MASKED\"'"}, "default": "NULL"},
    {"name": "people_emails", "columns": ["memory.main.people.email"], "default": "'hidden'"}
  ],
  "row_filters": [
    {"name": "own_country", "tag": {"name": "scope", "value": "country"},
     "filter": "country = access_policies_attribute('country')"},
    {"name": "growth_orders", "tables": ["lake.sales.orders"], "filter": "team = access_policies_attribute('team')"}
  ]
}$$;

SELECT id, email, age, country FROM lake.users;
-- 1  PII_MASKED  NULL  FR
-- 3  PII_MASKED  NULL  FR
```

While a connection hasn't set `access_policies`, the extension has no effect on it.

## The setting

- **Session only.** `SET access_policies = '<json>'` (or `SET SESSION`). `SET GLOBAL access_policies` is refused.
- **Validated at `SET` time.** Invalid JSON, unknown or missing fields, fields of the wrong type, duplicate policy names
  and a policy with zero or several selectors (`tag`, `columns`, `tables`) are errors, and the setting stays unset. So
  is SQL in a policy that doesn't parse or uses what it may not use (see "What a mask can use" and "The filter is bound
  on its own"). What depends on the table, such as its columns and their types, is checked when a query uses the
  policy (see "Failing closed").
- **Latched.** Once a connection has a value, every later `SET`, `SET SESSION` or `RESET` of `access_policies` fails,
  and so does `RESET ALL`. `{}` is valid: it means no policies, and it latches the setting too.
- **Fields.** `principal` (string, optional), `attributes` (object of strings, optional), `masks` and `row_filters`
  (lists, optional).
  A mask has a `name`, one selector, and optional `by_type` (object of SQL expressions keyed by type id) and `default`
  (SQL expression, `NULL` when missing). A `tag` selector is `{"name": n}` or `{"name": n, "value": v}`; a `columns`
  selector is a list of `catalog.schema.table.column` names, quoted like SQL identifiers when needed. A row filter has
  a `name`, a `tag` selector or a `tables` selector (a list of `catalog.schema.table` names), and a `filter` (SQL
  condition).

Two functions read the latched setting, so nothing in SQL can change what they return (`SET VARIABLE` has no effect):

- `access_policies_principal()` returns the `principal` field, or `NULL`.
- `access_policies_attribute(name)` returns that attribute, or `NULL`.

## Which columns and tables a policy matches

- **Tag selector**: a mask matches a column, and a row filter a table, whose DuckLake tag `name` has exactly the value
  `value` (any value without `value`). Names and values are compared exactly. A tag on a table never masks its columns.
  A tag on a field of a `STRUCT` column masks the whole column.
- **Columns and tables selectors**: columns or tables by name, in any catalog. Names are matched like DuckDB names (case-insensitively) against
  the table the query resolved, so `USE`, the search path, aliases, quoting and case don't matter.
- **Tags come from DuckLake's metadata tables**, `ducklake_tag` and `ducklake_column_tag` in
  `__ducklake_metadata_<catalog>`, read for the catalog's latest snapshot on every query (one metadata query per DuckLake
  catalog the query reads, and only when a policy could match a table of that catalog). A key named `comment` is a
  DuckLake comment, not a tag. Column tags are keyed by column id, so a tag follows a renamed column and a renamed table.
- **Time travel uses the latest tags.** `AT (VERSION => n)` and `AT (TIMESTAMP => ...)` read old rows with the tags
  of the latest snapshot, so going back to before a column was tagged doesn't show it in clear. A read
  `AT (TIMESTAMP => ...)` is refused when the snapshot DuckLake reads can't be told: when the times of the catalog's
  snapshots don't increase with their ids (clock skew between writers), or when its schema changed after the snapshot
  the transaction reads (in the transaction, since it started, or since the snapshot the catalog is attached at).
  `AT (VERSION => n)` has no such limit.
- **Changes from other connections apply to the next query**, including `EXECUTE` of a statement prepared before the
  change: while policies are set, prepared statements are bound again every time they run.
- Catalogs that aren't DuckLake have no tags: only the `columns` and `tables` selectors work there.

## Masks

- **Name and type don't change.** The mask's result is cast to the column's type. When that cast fails, the query fails
  with an error that names the policy and the column.
- **Errors raised by a mask don't show their message**: a failing `CAST` or function would quote the value it read
  (`Could not convert string 'alice@x.io'`). The query fails with an error that names the mask and the column, and
  nothing else. `error()` with a constant message keeps its message, since the policy chose it.
- **`by_type` keys are DuckDB type ids** (`VARCHAR`, `JSON`, `INTEGER`, `DECIMAL`, `TIMESTAMP WITH TIME ZONE`, `LIST`,
  `STRUCT`, `MAP`, ...), case-insensitive. Parameterized types match by id: `DECIMAL(18,2)` uses `DECIMAL` and
  `INTEGER[]` uses `LIST`. A `JSON` column uses its `JSON` key, or else its `VARCHAR` key. Other types use `default`.
- **What a mask can use**: constants, the column's real value as `val` (`left(val, 2) || '***'`, `sha256(val)`), the two
  `access_policies_*` functions and built-in scalar functions. It can't reference other columns or tables, subqueries,
  parameters, aggregates or window functions, macros or functions of other catalogs, or the functions described in
  [Functions in policies](#functions-in-policies). Function and type names always resolve to built-in ones, so a macro
  or type created by the user can't stand in for one.
- **Two masks on one column** is an error that names both policies, for any query on that table.
- **The query behaves as if the table stored the masked values**: projections, `*`, `* EXCLUDE`, `COLUMNS(...)`, the
  row as a struct (`SELECT u FROM t u`, `to_json(u)`), `WHERE`, joins, `GROUP BY`, `ORDER BY`, aggregates, window
  functions, subqueries, CTEs, views (whoever created them), `query()` and `query_table()`, `CREATE TABLE AS`,
  `INSERT ... SELECT`, `COPY ... TO`, `SUMMARIZE` and `stats()`. Nested types and `JSON` are masked as a whole.

## Row filters

- **A filter is a SQL condition over the table's real values** (not the masked ones), which can call the
  `access_policies_*` functions and built-in functions, name the table's columns with or without the table's name, and
  use subqueries (also correlated) over other tables, but not views. Those tables get their own policies inside the
  subquery.
- **Several filters on one table are combined with `AND`.**
- **Filter first, then mask**: the filters decide which rows exist, the masks apply to what is returned.
- **Hidden rows never affect results**: counts, aggregates, `GROUP BY`, window functions, joins, `EXISTS`, `IN`,
  views, CTEs, copies, `SUMMARIZE` and `stats()` only see the rows the filters let through. Errors raised by the
  user's own expressions (`error()`, a failing `CAST`, a division by zero) can't fire on hidden rows: DuckDB's secure
  view only pushes expressions that can throw past the filters once they are fenced, so they run after them.
- **The filter is bound on its own**: it sees the table's columns, not the columns, CTEs or parameters of the query.
  Functions (window functions included) and types resolve to built-in ones only, so a macro the user creates can't
  stand in for `access_policies_attribute` or `row_number`. Tables in its subqueries must be named with their catalog
  and schema (`lake.main.acl`), not in the `temp` or `system` catalogs, so that the search path, `USE` or a temporary
  table can't change what they refer to. `WITH`, table functions, sampling, parameters and the functions described in
  [Functions in policies](#functions-in-policies) are refused, also in `AT (...)`.
- **A filter that reads its own table** (directly or through other filters) is refused, as it would apply to itself.
- **Errors raised by a filter don't show their message**: the filter reads every row, hidden ones too, and a failing
  `CAST` or function would quote the value. The query fails with an error that names the filter and its table, and
  nothing else; `error()` with a constant message keeps its message.

## Functions in policies

A policy must give the same result for the same row whatever the session does, so its SQL can't call a built-in
function whose value the session can change or that changes from one call to the next. Every overload of every function
it calls is checked when the policies are set, and a function the policy calls that isn't a built-in one is refused
then. Each time a policy is applied, every function, macro and type that binding it resolves is checked again, also in
the bodies of built-in macros: it must be a built-in one, so a macro the user creates can't stand in for a function
they call (a temporary `string_split` for `split_part`). For the same reason a row filter can't read views: a view
resolves the names in its body through the session, where a temporary table or the search path could change them.

- **Volatile functions** are refused (`random`, `uuid`, `nextval`, `current_query`, ...), except `error()`, which is
  volatile because it raises an error, not because its value changes.
- **Functions that depend on the session** are refused (`getvariable`, `current_setting`, `current_schema`,
  `current_database`, ...), except the `access_policies_*` functions and the date and time functions (`now()`,
  `current_date`, `date_part`, ...): those depend on the time of the query and on `TimeZone` and `Calendar`, which a
  session with policies can't change.
- `getenv` is refused: it reads the environment of the process.

## Writes and DDL

A table that a mask or row filter of the session matches is read-only for that session. Refused on it: `INSERT` (also `BY NAME` and
`ON CONFLICT`), `UPDATE`, `DELETE`, `MERGE`, `TRUNCATE`, `COPY ... FROM`, every `ALTER TABLE` (renames included),
`COMMENT ON` (also of its indexes), `CREATE INDEX`, `DROP` (also `IF EXISTS`, and `DROP INDEX` of its indexes), any
`DROP ... CASCADE` in its catalog (CASCADE follows dependencies such as a sequence in a default or a type of a column,
across schemas),
`CREATE OR REPLACE`, and foreign keys that reference it (`CREATE TABLE probe(x VARCHAR REFERENCES people(email))` would
tell, value by value, what the column holds). Tables no policy matches stay writable: `CREATE TABLE memory.copy AS SELECT * FROM lake.users`
works, and the copy holds masked values.

A table that a foreign key links to a protected table, either way, is read-only too for `INSERT`, `UPDATE`, `DELETE`,
`MERGE` and `COPY ... FROM`, even when the key was made before the policies were set: whether an insert into the
referencing table succeeds tells whether a hidden row holds the key, and whether a delete from the referenced table
succeeds tells whether a hidden row references it.

Errors look like:

```
Permission Error: access_policies: INSERT on table lake.main.users is refused: the table is protected by "pii"
```

## Closing the other paths to the data

In a session with at least one policy (a session with `{}` is not restricted):

- **DuckLake functions** that return rows, change history, data files or statistics of tables, or that change data, are
  refused (table below).
- **The metadata catalogs** `__ducklake_metadata_*` are refused, for reads and writes, however they are named
  (qualified, through `USE`, `query_table()`). They hold column statistics, inlined rows and the tags themselves.
  The extension and DuckLake read them through connections of their own, so DuckLake tables keep working. A catalog
  named by `METADATA_CATALOG`, or that holds a `ducklake_snapshot` table, is a metadata catalog too. A metadata catalog
  or schema named only in a `ducklake` secret is not recorded with the DuckLake catalog, so the extension can't read
  its tags, and its tables are refused: give `METADATA_CATALOG` and `METADATA_SCHEMA` to `ATTACH` instead.
- **Files of attached databases.** File-reading table functions (`read_parquet`, `parquet_scan`, `read_csv*`,
  `read_json*`, `read_blob`, `read_text`, `glob`, `parquet_metadata`, `parquet_schema`, `sniff_csv`, `read_duckdb`,
  replacement scans such as `FROM 'file.parquet'`, and any other table function given a path) and `COPY ... TO/FROM` are
  refused on a path that holds the data of an attached DuckLake catalog: under its data path, and the schemas, tables,
  data files and delete files that its metadata records at absolute paths elsewhere (such as files registered with
  `ducklake_add_data_files`). They are refused on the file (and WAL) of any attached database too. So is a directory
  above a closed path, since directories are read and written recursively. Paths are normalized before the check:
  `file://`, relative paths (also against `file_search_path`), `./`, `..`, doubled slashes, case and symbolic links. A
  glob is refused when it could match a closed path. A path computed at run time (not a constant) is refused for
  `COPY`; for table functions DuckDB folds it before the bind. Paths must be given as `VARCHAR` (or lists, structs and
  maps of them): an argument of a type that the check can't read as text, such as `VARIANT` or `BLOB`, is refused.
- **Every table and pragma function is classified.** Each one is allowed, allowed once the paths it is given are
  checked, or refused; a function the extension doesn't know (one that a later version of DuckDB or another extension
  adds) is refused. Scalar functions are allowed, except the ones listed as refused: `json_serialize_plan`, since with
  `optimize := true` it returns the optimized plan inside the boundary of protected tables, which statistics over every
  row (hidden ones included) shape. `SELECT * FROM access_policies_function_rules()` lists the classification and the
  reason for each refusal.
- **Settings**: a session with policies can only change the settings known to leave the policies unchanged, and only
  for itself (`SET SESSION`, or settings that are per session by default): `schema` and `search_path` (`USE`),
  `enable_optimizer`, progress bar, profiling (`profiling_output` is checked like a file path), `errors_as_json` and
  `explain_output`. `SELECT * FROM access_policies_setting_rules()` lists them. Other settings are refused: some change
  what the SQL of policies computes (`default_collation`, `TimeZone`, `integer_division`, ...), some change where paths
  lead (`file_search_path`, `home_directory`), and global ones change other connections. Variables (`SET VARIABLE`)
  can be set, since policies can't read them.
- **Statements**: `ATTACH`, `DETACH`, `INSTALL`, `LOAD`, `UPDATE EXTENSIONS`, `ALTER DATABASE`, `EXPORT DATABASE`,
  `COPY FROM DATABASE`, `VACUUM`, `ANALYZE`, `CREATE TRIGGER` (trigger bodies run with the privileges of other
  connections), `CREATE SECRET` and `DROP SECRET` (secrets are shared by every connection, and decide where and with
  which credentials files are read and written), and statements added by parser extensions. `DROP` of an entry kind
  the extension doesn't know is refused.
- **Core functions** that read storage directly: `pragma_storage_info` / `PRAGMA storage_info` (minimum and maximum of
  every segment), `duckdb_table_sample` and `seq_scan`.
- **`PRAGMA disable_checkpoint_on_shutdown` and `PRAGMA enable_checkpoint_on_shutdown`**: they change the configuration
  of the database for every connection.
- **Turning optimizers off** (`SET SESSION enable_optimizer = false`, or `disabled_optimizers` set globally by another
  connection) changes nothing: the policies are applied when the query is planned, before the optimizer runs.

### DuckLake functions

Every function that DuckLake registers, and how the extension handles it:

| Function | Kind | Handling |
|---|---|---|
| `ducklake_snapshots` | table | allowed: snapshot ids, times, authors and the names of changed objects |
| `ducklake_current_snapshot`, `ducklake_last_committed_snapshot` | table | allowed: a snapshot id |
| `ducklake_settings` | table | allowed: catalog type and data path (the data path itself stays closed) |
| `ducklake_options` | table | allowed: the catalog's options |
| `ducklake_set_commit_message` | table | allowed: sets the message of the transaction's next commit |
| `ducklake_scan` | table | refused: reads table rows without the policies |
| `ducklake_table_insertions`, `ducklake_table_deletions` | table | refused: rows of the table's change history |
| `ducklake_table_changes` | table macro | refused through the two functions above, which it expands to |
| `ducklake_list_files`, `ducklake_table_info` | table | refused: data files of tables |
| `ducklake_add_data_files` | table | refused: adds files to a table |
| `ducklake_merge_adjacent_files`, `ducklake_rewrite_data_files`, `ducklake_cleanup_old_files`, `ducklake_delete_orphaned_files`, `ducklake_expire_snapshots`, `ducklake_flush_inlined_data` | table | refused: rewrite or remove data |
| `ducklake_set_option` | table | refused: can change the data path |
| `ducklake_commit` | table | refused: commits to the metadata directly |
| any other `ducklake_*` table function | table | refused: not known to be safe (forks and later versions) |
| `murmur3_32` | scalar | allowed: a hash of its argument, which goes through the masks |
| `ducklake_unreadable_macro_default` | scalar | allowed: raises an error about a macro default |
| `ducklake` secret type | secret | refused through `CREATE SECRET`; `ATTACH`, the only statement that uses it, is refused |

Table functions are guarded by wrapping their bind callbacks in the catalog when the extension loads, and again when any
other extension loads, so functions copied by other extensions (DuckLake copies `parquet_scan`) are guarded too. A
check after binding catches any table function scan the wrapping missed.

## EXPLAIN

A protected table shows up as a secure-view boundary named after the table, its row filters and the masks applied,
with the filters of the query pushed into it. It shows neither the plan inside the boundary nor the SQL of the
policies:

```
EXPLAIN SELECT email FROM people WHERE id = 1;
╭─ Secure View ─────────────────────────────────────────────────────────────────────────────────╮
│ View:                                                                                         │
│ access_policies: ex.main.people (row filters: "own_country"; masks: "people_emails" on email) │
│ Filters: id = 1                                                                               │
│ ~1 row                                                                                        │
╰───────────────────────────────────────────────────────────────────────────────────────────────╯
```

## Performance

- **No overhead when nothing matches.** A session without policies, a table no policy matches, and a query that reads
  no masked column of a table that only masks protect get the same plan as without the extension.
- **Pushdown still works.** The boundary is DuckDB's secure view: filters of the query that can't throw are pushed
  through it to the scan (`WHERE id = 1` still uses the scan's filters and zone maps); filters that could throw stay
  above it, so they never see rows or values they shouldn't. Since EXPLAIN hides what is inside the boundary, the pushed
  filters show on the boundary.
- Statistics of protected tables don't cross the boundary, so they can't leak through `stats()` or through plans.
- A filtered table's scan is given every column, so that filters can use any of them; the optimizer removes the ones
  that neither the filters nor the query use (with the optimizer off, every column is read).

## Failing closed

The query fails rather than returning unprotected data when:

- a mask doesn't bind or doesn't cast (for example after the column's type changed), or matches a generated column;
- a row filter doesn't bind (for example after a column it uses was dropped), reads its own table, or fails when it
  runs (without the message of the error, which could quote a value);
- a mask fails when it runs (without the message of the error either);
- two masks match one column;
- tags can't be read, or a DuckLake table or column can't be found in the metadata (for example time travel to a table
  or column that was dropped since), or the transaction changed the schema of the DuckLake catalog;
- a query shape can't be checked (a `COPY` path that isn't constant, a `DROP` of an entry kind the extension doesn't
  know).

## Limitations

- **The policies are visible to the session**: `current_setting('access_policies')` returns the JSON, including the
  mask expressions. Don't put secrets in them.
- **Only the data files and database files are closed.** Other files stay readable and writable; use
  `enable_external_access`, `allowed_directories` and `lock_configuration` on the host side for those.
- **Masks and filters can only call built-in functions**, not macros or functions of other catalogs, and not those
  that depend on the session or change from call to call. Use `access_policies_attribute` to make them depend on the
  principal.
- **Tables that row filters read should not be writable by the session**: a filter such as
  `id IN (SELECT user_id FROM lake.main.acl ...)` trusts `lake.main.acl`. Protect such tables with a policy of the
  session (protected tables are read-only) or keep them in a catalog the session can't write.
- **Row filters can't use generated columns** (the scan doesn't read them), views, `WITH`, table functions or sampling;
  tables in their subqueries must be fully qualified.
- **A DuckLake table is found by its name at the snapshot the transaction reads**, and its tags and names at the
  latest snapshot: a table renamed or replaced by another connection during the transaction keeps the policies of the
  table the transaction reads. A transaction that changes the schema of a DuckLake catalog (creates, alters or drops
  anything in it) can't read the catalog's tables until it commits, since its changes are not in the metadata yet.
  Time travel to a table or column that no longer exists at the latest snapshot is refused.
- **Rows inlined by DuckLake** live in the metadata catalog, which is refused; DuckLake still reads them for queries on
  the table.
- **Table function guard capacity**: the extension guards up to 1024 distinct bind callbacks of each kind. If loading
  an extension registers more, connections with policies refuse every statement.
- **The number of rows of a table, hidden ones included, can be estimated**: `duckdb_tables().estimated_size` and the
  cardinality estimates of `EXPLAIN` come from the table's storage, not from what the filters let through.
- **Prepared statements** are bound again on every `EXECUTE` while policies are set, so that tag changes apply.
- Views and view columns have no tags of their own: a view is protected through the tables it reads.

## Building

```sh
git submodule update --init --recursive
export VCPKG_TOOLCHAIN_PATH=<vcpkg>/scripts/buildsystems/vcpkg.cmake   # DuckLake depends on roaring
GEN=ninja make
```

The `duckdb` submodule is pinned to the `altertable-v2.0-cyanoptera` branch of
[altertable-ai/duckdb](https://github.com/altertable-ai/duckdb), `extension-ci-tools` to a commit that builds it, and
`ducklake` to a commit of [altertable-ai/ducklake](https://github.com/altertable-ai/ducklake) that builds against it.
`extension_config.cmake` builds DuckLake (and `parquet`, `json`) with the extension, so tests can `require ducklake`.

This builds the loadable `./build/release/extension/access_policies/access_policies.duckdb_extension` (and DuckLake's,
under `./build/release/extension/ducklake/`), and `./build/release/test/unittest`, whose tests load them with
`require`. The shell `./build/release/duckdb` doesn't have them built in: start it with `-unsigned` and `LOAD` the two
files.

## Testing

```sh
make test
```

runs every test in `test/sql` twice: as is, then with `test/configs/optimizer_off.json`, which turns the optimizer off
on every connection. To run one file: `./build/release/test/unittest test/sql/b_masking.test` (add
`--test-config test/configs/optimizer_off.json` for the second mode).

| File | Covers |
|---|---|
| `a_configuration.test` | the setting: validation, latching, scopes, the functions |
| `b_masking.test`, `b_masking_policies.test` | masks: tags, selectors, types, query shapes, time travel, renames, refusals |
| `c_row_filters.test`, `c_row_filters_policies.test` | row filters: tags, selectors, AND, filter before mask, hidden rows, subqueries, refusals |
| `d_writes.test` | writes and DDL on protected and unprotected tables |
| `e_closed_paths.test` | DuckLake functions, metadata catalogs, data files, statements, optimizer settings |
| `f_performance.test` | plain plans when nothing matches, EXPLAIN, pushdown |
| `g_concurrency.test` | connections with different policies (masked, filtered, unrestricted), and tag changes, at the same time |
| `h_snapshots.test` | tables resolved at the snapshot the transaction reads, renames, time zones of `AT (TIMESTAMP)` |
| `i_time_travel.test` | `AT (TIMESTAMP)` reads refused when the snapshot DuckLake reads can't be told |
| `j_metadata_connection.test` | macros, global settings and secrets don't change how the metadata is read |

`test/sql/setup/ducklake_users.test_template` attaches a DuckLake catalog and prepares statements that tag and untag
columns by writing to its metadata tables.

Formatting and static checks: `make format-check` and `make tidy-check` (on macOS, pass the SDK to clang-tidy:
`SDKROOT=$(xcrun --show-sdk-path) make tidy-check`).
