# access_policies

[![CI](https://github.com/altertable-ai/duckdb-access_policies/actions/workflows/CI.yml/badge.svg)](https://github.com/altertable-ai/duckdb-access_policies/actions/workflows/CI.yml)
[![DuckDB](https://img.shields.io/badge/DuckDB-v2.0.1-fff100?logo=duckdb)](https://github.com/duckdb/duckdb/releases/tag/v2.0.1)
[![DuckLake](https://img.shields.io/badge/DuckLake-v2.0-fff100?logo=duckdb)](https://github.com/duckdb/ducklake/tree/v2.0-cyanoptera)
[![License: MIT](https://img.shields.io/badge/license-MIT-blue.svg)](LICENSE)

**Column masks and row filters for DuckDB.** Hand a connection to an untrusted user, an agent or a BI tool, and it
only ever sees the rows and values its policies allow, whatever SQL it runs.

Running arbitrary SQL on behalf of someone else is where data access quietly leaks. A view over the sensitive table
is one `SELECT * FROM lake.users` away from being bypassed; a filtered table can still be counted, joined, exported,
read through its Parquet files, its change history or its statistics. `access_policies` enforces the policies inside
DuckDB's planner, on every query of the connection, and closes the paths around them.

- **Policies in SQL.** `CREATE TEMP MASKING POLICY` and `CREATE TEMP ROW FILTER POLICY` declare the policies of a
  connection, and `SET lock_access_policies = true` freezes them. An error names the statement, so the policy at fault.
- **Tag-driven or by name.** Mask columns by the tags stored in
  [DuckLake](https://github.com/duckdb/ducklake)'s metadata (`pii`), or by name, in any catalog. Tag a new
  column and it is masked on the next query, on every connection.
- **Read-only DuckLake.** A DuckLake catalog that a policy of the connection can match must be attached `READ_ONLY`;
  attached read-write, its tables are refused. Other catalogs stay as attached. Whatever manages the lake writes its
  data and tags through an attach of its own.
- **Masks that keep the schema.** A masked column keeps its name and type; the mask is any SQL expression over its
  value (`'***'`, `left(val, 2) || '***'`, `sha256(val)`, `round(val, -4)`), with one overload per type.
- **Row filters with real logic.** A filter is a SQL condition over the table's columns, with subqueries over other
  tables (an ACL, a team membership table).
- **The query behaves as if the table only held what it may see.** `WHERE`, joins, aggregates, window functions,
  views, CTEs, `CREATE TABLE AS`, `COPY ... TO`, `SUMMARIZE` and `stats()` all see the filtered rows and the masked
  values. Counting how many emails end in `@corp.com` returns 0.
- **Closed side doors.** Writes to protected tables, DuckLake's change-history and file functions, the metadata
  catalogs, the Parquet files behind the tables, `ATTACH`, `LOAD`, settings that change what policies compute, and
  any function the extension doesn't know are refused while policies are set.
- **Fails closed.** A mask that no longer binds, tags that can't be read, a query shape that can't be checked: the
  query fails rather than returning data in clear. Errors raised by a policy never quote the value it read.
- **Plain plans when nothing matches.** Connections without policies are left alone, and tables without policies get
  the plain plan; protected ones go through a [secure view](#the-secure-view), so filters still push down to the scan
  and its zone maps. Finding a DuckLake table's tags takes one metadata query per catalog and statement (see
  [metadata queries](#metadata-queries)).
- **Policy-agnostic.** The host decides which policies apply to a principal and runs their statements on its
  connection. The extension knows nothing about users, roles or where policies come from.

## Contents

- [Quick start](#quick-start)
- [Installation](#installation)
- [How a host uses it](#how-a-host-uses-it)
- [Policy statements](#policy-statements)
- [Selecting columns and tables](#selecting-columns-and-tables)
- [Masks](#masks)
- [Row filters](#row-filters)
- [Hiding catalogs, schemas and tables](#hiding-catalogs-schemas-and-tables)
- [Functions in policies](#functions-in-policies)
- [Writes and DDL](#writes-and-ddl)
- [Closing the other paths to the data](#closing-the-other-paths-to-the-data)
- [How it works](#how-it-works)
- [EXPLAIN](#explain)
- [Performance](#performance)
- [Failing closed](#failing-closed)
- [Limitations](#limitations)
- [Development](#development)
- [Contributing](#contributing)
- [License](#license)

## Quick start

First, prepare a lake as whatever manages it would. Start the shell built from this repository (see
[installation](#installation)), load DuckLake and attach a lake read-write:

```sql
LOAD './build/release/extension/ducklake/ducklake.duckdb_extension';

ATTACH 'ducklake:lake.ducklake' AS lake (DATA_PATH 'lake_data/');

CREATE TABLE lake.customers(
  id INTEGER, name VARCHAR, email VARCHAR,
  phone VARCHAR, country VARCHAR, plan VARCHAR
);
INSERT INTO lake.customers VALUES
  (1, 'Alice Martin', 'alice@acme.fr',  '+33 6 12 34 56 78', 'FR', 'pro'),
  (2, 'Bob Smith',    'bob@corp.com',   '+1 415 555 0100',   'US', 'free'),
  (3, 'Chloé Dubois', 'chloe@mail.fr',  '+33 7 98 76 54 32', 'FR', 'enterprise'),
  (4, 'Dan Lee',      'dan@startup.io', '+1 212 555 0199',   'US', 'pro');
```

Tags live in DuckLake's metadata tables, and whatever manages the catalog writes them. Tag `email` and `phone` as
`pii`:

```sql
INSERT INTO __ducklake_metadata_lake.ducklake_column_tag
SELECT c.table_id,
       c.column_id,
       (SELECT max(snapshot_id)
        FROM __ducklake_metadata_lake.ducklake_snapshot),
       NULL,
       'pii',
       'true'
FROM __ducklake_metadata_lake.ducklake_column c
JOIN __ducklake_metadata_lake.ducklake_table t USING (table_id)
WHERE t.table_name = 'customers'
  AND c.column_name IN ('email', 'phone')
  AND c.end_snapshot IS NULL;
```

Quit that shell, and start another one for the connection you hand over: it loads the extension and attaches the
lake read-only. Then create the policies of a French support agent on it, and lock them. The policy statements come
from the extension's grammar, which the connection activates first. Every column tagged `pii` is masked, and the
customers table only shows French customers:

```sql
LOAD './build/release/extension/ducklake/ducklake.duckdb_extension';
LOAD './build/release/extension/access_policies/access_policies.duckdb_extension';

ATTACH 'ducklake:lake.ducklake' AS lake (DATA_PATH 'lake_data/', READ_ONLY);

SET active_grammar_extensions = ['access_policies'];

CREATE TEMP MASKING POLICY pii
  ON TAG pii
  AS (val VARCHAR) -> '***',
     (val)         -> NULL;

CREATE TEMP ROW FILTER POLICY own_country
  ON lake.main.customers
  USING (country = 'FR');

SET lock_access_policies = true;

SELECT * FROM lake.customers;
```

```text
┌───────┬──────────────┬─────────┬─────────┬─────────┬────────────┐
│  id   │     name     │  email  │  phone  │ country │    plan    │
│ int32 │   varchar    │ varchar │ varchar │ varchar │  varchar   │
├───────┼──────────────┼─────────┼─────────┼─────────┼────────────┤
│     1 │ Alice Martin │ ***     │ ***     │ FR      │ pro        │
│     3 │ Chloé Dubois │ ***     │ ***     │ FR      │ enterprise │
└───────┴──────────────┴─────────┴─────────┴─────────┴────────────┘
```

The query behaves as if the table only held those values. Filtering, grouping and aggregating don't reveal anything
more:

```sql
SELECT count(*) FROM lake.customers WHERE email LIKE '%@corp.com';
-- 0

SELECT plan, count(*) FROM lake.customers GROUP BY plan;
-- enterprise 1, pro 1
```

And the paths around the policies are closed:

```sql
DROP MASKING POLICY pii;
-- Permission Error: access_policies: DROP MASKING POLICY is refused: the
-- policies of this connection are locked (lock_access_policies)

UPDATE lake.customers SET email = 'x' WHERE id = 1;
-- Permission Error: access_policies: UPDATE on table lake.main.customers is
-- refused: the table is protected by "pii", "own_country"

SELECT * FROM ducklake_table_insertions('lake', 'main', 'customers', 0, 10);
-- Permission Error: access_policies: table function ducklake_table_insertions
-- is refused while policies are set: it returns rows of tables without
-- applying the policies

SELECT * FROM read_parquet('lake_data/**/*.parquet');
-- Permission Error: access_policies: table function read_parquet is refused:
-- "lake_data/**/*.parquet" is in the data of DuckLake catalog "lake", which
-- cannot be read or written directly while policies are set

SET TimeZone = 'UTC';
-- Permission Error: access_policies: SET TimeZone is refused while policies
-- are set: the setting is not known to leave the policies unchanged
-- (access_policies_setting_rules() lists the settings that can be changed)
```

Policies don't need DuckLake: a mask can select columns by name, and both kinds of policy name their tables in any
catalog. In a new connection (the first one's policies are locked), a manager sees the employees of the teams they
lead, looked up in a `teams` table, with emails reduced to their domain and salaries rounded:

```sql
CREATE TABLE employees(
  id INTEGER, name VARCHAR, email VARCHAR,
  salary DECIMAL(10,2), team VARCHAR
);
INSERT INTO employees VALUES
  (1, 'Alice', 'alice@acme.com', 98000, 'growth'),
  (2, 'Bob',   'bob@acme.com',   87000, 'platform'),
  (3, 'Chloé', 'chloe@acme.com', 105000, 'growth');
CREATE TABLE teams(lead VARCHAR, team VARCHAR);
INSERT INTO teams VALUES ('ann', 'growth');

SET active_grammar_extensions = ['access_policies'];

CREATE TEMP MASKING POLICY email_domain
  ON COLUMN email IN memory.main.employees
  AS (val VARCHAR) -> '***@' || split_part(val, '@', 2);

CREATE TEMP MASKING POLICY salary_band
  ON COLUMN salary IN memory.main.employees
  AS (val DECIMAL) -> round(val, -4);

CREATE TEMP ROW FILTER POLICY my_teams
  ON memory.main.employees
  USING (team IN (SELECT team FROM memory.main.teams WHERE lead = 'ann'));

SET lock_access_policies = true;

SELECT * FROM employees;
```

```text
┌───────┬─────────┬──────────────┬───────────────┬─────────┐
│  id   │  name   │    email     │    salary     │  team   │
│ int32 │ varchar │   varchar    │ decimal(10,2) │ varchar │
├───────┼─────────┼──────────────┼───────────────┼─────────┤
│     1 │ Alice   │ ***@acme.com │     100000.00 │ growth  │
│     3 │ Chloé   │ ***@acme.com │     110000.00 │ growth  │
└───────┴─────────┴──────────────┴───────────────┴─────────┘
```

`CREATE TABLE export AS SELECT * FROM employees` works, and the copy holds these two rows, masked.

## Installation

The extension builds against stock, unpatched [DuckDB v2.0.1](https://github.com/duckdb/duckdb/releases/tag/v2.0.1)
and [DuckLake](https://github.com/duckdb/ducklake) (branch `v2.0-cyanoptera`), both from upstream: it needs no fork of
either. It is not distributed as a community extension: build it from source.

### Building from source

```bash
git clone --recurse-submodules https://github.com/altertable-ai/duckdb-access_policies.git
cd duckdb-access_policies
# DuckLake depends on roaring, installed through vcpkg
export VCPKG_TOOLCHAIN_PATH=<vcpkg>/scripts/buildsystems/vcpkg.cmake
GEN=ninja make
```

The build produces:

- `./build/release/extension/access_policies/access_policies.duckdb_extension`, the loadable extension;
- `./build/release/extension/ducklake/ducklake.duckdb_extension`, DuckLake built against the same DuckDB;
- `./build/release/duckdb`, a DuckDB shell, and `./build/release/test/unittest`, the test runner.

The shell doesn't have the two extensions built in: start it with `-unsigned` and load the files.

```bash
./build/release/duckdb -unsigned
```

```sql
LOAD './build/release/extension/ducklake/ducklake.duckdb_extension';
LOAD './build/release/extension/access_policies/access_policies.duckdb_extension';
```

The `duckdb` submodule is pinned to the `v2.0.1` release tag of [duckdb/duckdb](https://github.com/duckdb/duckdb),
`ducklake` to a commit of [duckdb/ducklake](https://github.com/duckdb/ducklake)'s `v2.0-cyanoptera` branch that builds
against it, and `extension-ci-tools` to a commit that builds them. `extension_config.cmake` builds DuckLake (and `parquet`,
`json`, `icu`) with the extension, so tests can `require ducklake`.

## How a host uses it

The extension is meant for a host (an API server, an MCP server, a notebook backend) that runs SQL it doesn't trust,
with **one connection per principal**:

1. Open a connection, `LOAD` the extensions and `ATTACH` the catalogs the principal may use. `ATTACH`, `LOAD` and
   `CREATE SECRET` are refused once the connection has a policy. Attach `READ_ONLY` the DuckLake catalogs that its
   policies can match (see [metadata queries](#metadata-queries)): while policies are set, the tables of such a
   catalog attached read-write are refused, since the extension can only tell which table a statement reads when the
   transaction can't have changed the catalog's schema. Other catalogs stay as attached. Tags are written by other
   connections (or processes) that attach the catalog read-write, on the same metadata.
2. Decide which policies apply to the principal (from your users, roles, groups, whatever), and run a script on the
   connection: `SET active_grammar_extensions = ['access_policies']`, their `CREATE TEMP ... POLICY` statements, then
   `SET lock_access_policies = true`. The script can be one query, statements separated by `;`.
3. Hand the connection over. Every statement it runs from then on is checked, and its policies can't change.

A connection without policies is not affected at all, so trusted connections (the host's own, an admin's, the one
that writes the tags) keep working as usual in the same database. A principal no policy applies to gets a script that
only locks: its connection isn't restricted, and can't create policies either.

Without the lock, the connection could drop its own policies: the lock is what makes them binding. A policy applies
from the statement after the one that creates it, locked or not.

The extension only closes the paths to data that it protects. Lock down the rest of the process on the host side,
with `enable_external_access`, `allowed_directories` and `lock_configuration`. Two more things are the host's:

- **Check that every statement of the script succeeded** before handing the connection over. A statement that is
  refused (a policy whose SQL is invalid, a visibility policy that hides the current schema) changes nothing, which
  leaves the connection less restricted than intended.
- **Turn off `autoinstall_known_extensions` and `autoload_known_extensions`** (before `lock_configuration`) unless
  the principal may load extensions: `LOAD` is refused once policies are set, but DuckDB loads a known extension by
  itself when a statement names one of its functions, settings or file types (`FROM 'https://...'`, `sqlite_scan`,
  `start_ui()`), and installs it first when auto-install is on. The functions of an extension loaded that way are
  refused like any table function the extension doesn't know, but its code runs in the process.

## Policy statements

The statements are added to DuckDB's grammar by the grammar extension `access_policies`. Like any grammar extension,
it applies to the connections that activate it, before their first policy statement:

```sql
SET active_grammar_extensions = ['access_policies'];
```

Without it, the statements are syntax errors. `active_grammar_extensions` replaces the list of the connection's grammar
extensions, so list the others it uses too. A connection with policies can't change it: like most settings, it is
refused while policies are set.

```sql
CREATE TEMP MASKING POLICY name
  ON { TAG tag [= 'value'] [, ...] | COLUMN column [, ...] }
  [IN tables [, ...]]
  AS (val TYPE) -> expression [, ...] [, (val) -> expression]

CREATE TEMP ROW FILTER POLICY name
  ON tables [, ...]
  USING (condition)

CREATE TEMP VISIBILITY POLICY name
  ON { CATALOG catalog | SCHEMA catalog.schema | TABLE catalog.schema.name | TAG tag [= 'value'] } [, ...]

DROP [TEMP] { MASKING | ROW FILTER | VISIBILITY } POLICY [IF EXISTS] name

SET lock_access_policies = true
```

A visibility policy lists what the connection sees (see [hiding catalogs, schemas and
tables](#hiding-catalogs-schemas-and-tables)). `CATALOG`, `SCHEMA`, `TABLE` and `TAG` apply to the names after them,
until the next one: `ON TABLE a.b.c, a.b.d, SCHEMA a.e`.

where `tables` is one of:

| Form | Selects |
|---|---|
| `catalog.schema.table` | that table |
| `ALL TABLES IN SCHEMA catalog.schema` | every table of the schema, including the ones created later |
| `ALL TABLES IN CATALOG catalog` | every table of the catalog, including the ones created later |

For example, the policies of an analyst who reads the rows of one site, with personal data masked:

```sql
CREATE TEMP MASKING POLICY pii_masking
  ON TAG pii
  AS (val VARCHAR) -> left(val, 2) || '***',
     (val JSON)    -> '"***"',
     (val DECIMAL) -> round(val, -3),
     (val DATE)    -> date_trunc('year', val),
     (val)         -> NULL;

CREATE TEMP MASKING POLICY salary_band
  ON COLUMN salary IN lake.hr.employees
  AS (val DECIMAL) -> round(val, -4);

CREATE TEMP ROW FILTER POLICY site_12
  ON ALL TABLES IN CATALOG shipments, ALL TABLES IN SCHEMA dbt.main
  USING (site_id = 12);

SET lock_access_policies = true;
```

- **`TEMP` only.** Policies live for the connection, like temporary tables, macros and secrets.
- **Names** are identifiers (double-quoted when needed), unique across masks and row filters, compared
  case-insensitively.
- **Names in `ON` and `IN` are fully qualified**: a table is `catalog.schema.table`, a schema `catalog.schema`, so
  that `USE`, the search path or a temporary table can't change what a policy covers.
- **Validated when it runs.** A syntax error, in the statement or in the SQL of a mask or filter, is a parser error
  that points at it. SQL that uses what it may not use (see [what a mask can use](#what-a-mask-can-use) and
  [the filter is bound on its own](#the-filter-is-bound-on-its-own)), an unknown type, two overloads for one type,
  a name already taken, or a `DROP` of a policy that doesn't exist are errors, and change nothing:

  ```sql
  CREATE TEMP MASKING POLICY m
    ON COLUMN email
    AS (val VARCHAR) -> random()::VARCHAR;
  -- Invalid Input Error: access_policies: masking policy "m" cannot call
  -- random: its value can change from one call to the next
  ```

  What depends on the table, such as its columns and their types, is checked when a query uses the policy (see
  [failing closed](#failing-closed)).
- **Locked.** Once `SET lock_access_policies = true` has run, every `CREATE` and `DROP` of a policy is refused, and so
  is every later `SET`, `SET SESSION` or `RESET` of `lock_access_policies`. `SET GLOBAL lock_access_policies` is
  refused.

`duckdb_access_policies()` lists the policies of the connection, as written:

```sql
FROM duckdb_access_policies();
```

| policy_name | policy_type | target | body |
|---|---|---|---|
| pii_masking | MASKING | `TAG pii` | `(val VARCHAR) -> (left(val, 2) \|\| '***'), ...` |
| salary_band | MASKING | `COLUMN salary IN lake.hr.employees` | `(val DECIMAL) -> round(val, -4)` |
| site_12 | ROW FILTER | `ALL TABLES IN CATALOG shipments, ALL TABLES IN SCHEMA dbt.main` | `(site_id = 12)` |

## Selecting columns and tables

- **`ON TAG`**: a mask matches a column that has any of the DuckLake tags, with exactly the value given after `=`
  (any value without one). Names and values are compared exactly. A tag on a field of a `STRUCT` column masks the
  whole column. Tags on tables select no columns.
- **`ON COLUMN`**: a mask matches the columns with any of these names.
- **`IN`** narrows a mask to tables; without it, a mask applies to the columns it matches in every table of every
  catalog. A row filter's `ON` names its tables the same way.
- **Names are matched like DuckDB names** (case-insensitively) against the table the query resolved, so `USE`, the
  search path, aliases, quoting and case don't matter. `ALL TABLES IN ...` is resolved at query time, so a table
  created after the policy is covered.
- **Tags come from DuckLake's metadata tables**, `ducklake_column_tag` in `__ducklake_metadata_<catalog>`, read for
  the catalog's latest snapshot on every statement (see [metadata queries](#metadata-queries) for how many queries that
  takes, and when). A key named `comment` is a DuckLake comment, not a tag. Column tags are keyed by column id, so a
  tag follows a renamed column and a renamed table, and names in policies refer to the latest snapshot.
- **Changes from other connections apply to the next query**, including `EXECUTE` of a statement prepared before the
  change: while a connection has policies, prepared statements are bound again every time they run.
- **Time travel uses the latest tags.** `AT (VERSION => n)` and `AT (TIMESTAMP => ...)` read old rows with the tags of
  the latest snapshot, so going back to before a column was tagged doesn't show it in clear. A read
  `AT (TIMESTAMP => ...)` is refused when the snapshot DuckLake reads can't be told: when the times of the catalog's
  snapshots don't increase with their ids (clock skew between writers), or when its schema changed after the snapshot
  the transaction reads (in the transaction, since it started, or since the snapshot the catalog is attached at).
  `AT (VERSION => n)` has no such limit.
- Catalogs that aren't DuckLake have no tags: `ON TAG` selects nothing there, without an error. Mask their columns by
  name.

## Masks

```sql
CREATE TEMP MASKING POLICY pii
  ON TAG pii = 'true'
  AS (val VARCHAR) -> left(val, 2) || '***',
     (val JSON)    -> '"***"',
     (val DECIMAL) -> round(val, -3),
     (val)         -> NULL;
```

- **Name and type don't change.** The mask's result is cast to the column's type. When that cast fails, the query
  fails with an error that names the policy and the column.
- **One overload per type.** The body follows DuckDB's macro syntax: each overload names its parameter, the column's
  real value, and a DuckDB type id (`VARCHAR`, `JSON`, `INTEGER`, `DECIMAL`, `TIMESTAMP WITH TIME ZONE`, `LIST`,
  `STRUCT`, `MAP`, ...), case-insensitive and without parameters. Parameterized types match by id: `DECIMAL(18,2)`
  uses `DECIMAL` and `INTEGER[]` uses `LIST`. A `JSON` column uses its `JSON` overload, or else its `VARCHAR` one.
  Other types use the overload without a type, or are masked with `NULL` when there is none: a column a mask matches
  is never left in clear.
- **Each overload is bound only against columns of its type**, which is why the types are part of the statement and not
  a `CASE typeof(val)` in one expression: DuckDB binds every branch of a `CASE`, so a `round(val, -3)` branch would
  fail on a `VARCHAR` column even when it is never taken.
- **The query behaves as if the table stored the masked values**: projections, `*`, `* EXCLUDE`, `COLUMNS(...)`, the
  row as a struct (`SELECT u FROM t u`, `to_json(u)`), `WHERE`, joins, `GROUP BY`, `ORDER BY`, aggregates, window
  functions, subqueries, CTEs, views (whoever created them), `query()` and `query_table()`, `CREATE TABLE AS`,
  `INSERT ... SELECT`, `COPY ... TO`, `SUMMARIZE` and `stats()`. Nested types and `JSON` are masked as a whole.
- **One mask per column: the last one.** When several masks match a column, the one created last applies, and only
  that one. A mask dropped and created again counts as created last. Since tags are read at query time, which masks
  match a column can change from one query to the next: the order of creation is what decides between them.
- **Errors raised by a mask don't show their message**: a failing `CAST` or function would quote the value it read
  (`Could not convert string 'alice@x.io'`). The query fails with an error that names the mask and the column, and
  nothing else. `error()` with a constant message keeps its message, since the policy chose it.

### What a mask can use

Constants, the column's real value as `val` (`left(val, 2) || '***'`, `sha256(val)`), the two `access_policies_*`
functions and built-in scalar functions. It can't reference other columns or tables, subqueries, parameters,
aggregates or window functions, macros or functions of other catalogs, or the functions described in
[functions in policies](#functions-in-policies). Function and type names always resolve to built-in ones, so a macro
or type created by the user can't stand in for one.

## Row filters

A row filter's `USING` is one SQL condition. A filter that shows the documents that `ann` owns or that an ACL table
shares with her reads:

```sql
CREATE TEMP ROW FILTER POLICY readable_documents
  ON lake.main.documents
  USING (
    owner = 'ann'
    OR id IN (
      SELECT doc_id
      FROM lake.main.acl
      WHERE reader = 'ann'
    )
  );
```

- **A filter is a SQL condition over the table's real values** (not the masked ones), which can call built-in
  functions, name the table's columns with or without the table's name, and use subqueries (also correlated) over
  other tables, but not views. Those tables get their own policies inside the subquery.
- **The same filter for every table it names.** A filter over `ALL TABLES IN CATALOG c` names columns that every table
  of `c` must have: a query on a table without them fails (see [failing closed](#failing-closed)).
- **No principal attributes.** A filter doesn't depend on who reads: the host writes the principal's values in it
  (`owner = 'ann'`), or creates one policy per value (one per site, each for the principals of that site).
- **Several filters on one table are combined with `AND`.**
- **Filter first, then mask**: the filters decide which rows exist, the masks apply to what is returned.
- **Hidden rows never affect results**: counts, aggregates, `GROUP BY`, window functions, joins, `EXISTS`, `IN`,
  views, CTEs, copies, `SUMMARIZE` and `stats()` only see the rows the filters let through. Errors raised by the
  user's own expressions (`error()`, a failing `CAST`, a division by zero) can't fire on hidden rows: DuckDB's secure
  view only pushes expressions that can throw past the filters once they are fenced, so they run after them.
- **A filter that reads its own table** (directly or through other filters) is refused, as it would apply to itself.
- **Errors raised by a filter don't show their message**: the filter reads every row, hidden ones too, and a failing
  `CAST` or function would quote the value. The query fails with an error that names the filter and its table, and
  nothing else; `error()` with a constant message keeps its message.

### The filter is bound on its own

It sees the table's columns, not the columns, CTEs or parameters of the query. Functions (window functions included)
and types resolve to built-in ones only, so a macro the user creates can't stand in for `split_part` or
`row_number`. Tables in its subqueries must be named with their catalog and schema (`lake.main.acl`), not in the
`temp` or `system` catalogs, so that the search path, `USE` or a temporary table can't change what they refer to.
`WITH`, table functions, sampling, parameters and the functions described in
[functions in policies](#functions-in-policies) are refused, also in `AT (...)`.

## Hiding catalogs, schemas and tables

`visible` is an allow-list, as in Snowflake and Databricks: the connection sees what it lists, and everything else
behaves as if it didn't exist, with the errors DuckDB raises for missing objects.

It is made of the connection's visibility policies, created before the lock:

```sql
CREATE TEMP VISIBILITY POLICY analyst_scope
  ON CATALOG memory,
     SCHEMA lake.sales,
     TABLE lake.main.customers, lake.main.orders_view,
     TAG domain = 'sales';
```

Below, `visible` is what the visibility policies of the connection list, together: a connection with several sees
what any of them lists. `TABLE` lists any entry of a schema by name: table, view, macro, sequence, type. `TAG` lists
the DuckLake tables and views with that tag.

- **What is visible**: a listed catalog and everything in it; a listed schema, everything in it, and its catalog (not
  the catalog's other schemas); a listed or tagged table, and its schema and catalog (not their other entries). The
  `system` and `temp` catalogs are always visible: built-in functions, and what the session creates in `temp`. A schema
  is *fully visible* when it or its catalog is listed, and *partly visible* when it is only the parent of listed or
  tagged tables. A schema nested in another one is visible only when its catalog is listed.
- **A visibility policy alone restricts the connection**, as masks or row filters do. Without one, everything is
  visible.
- **A DuckLake table is visible for what it is now**, as policies apply to it: by its name and its tags at the latest
  snapshot, not by the name it has in the snapshot read. A read `AT (VERSION => n)` or `AT (TIMESTAMP => ...)`, or in a
  transaction that started earlier, of a name that was then a table renamed since fails as for a missing table when
  that table is not visible now (when another connection renamed a hidden table and gave its name to a visible one).
  A visible table is still read at a snapshot where it has its name.
- **Hidden objects fail as missing ones**: every name the connection resolves (tables, views, macros, functions of a
  schema, sequences, types, schemas) is checked, and a hidden object raises exactly DuckDB's error for a missing one,
  with the name as written and its position. A table in a hidden schema or catalog gets DuckDB's
  `Table with name "x.y.t" does not exist because schema "x.y" does not exist.`
- **No suggestions**: catalog errors carry no `Did you mean ...?` (DuckDB looks for similar names in every schema,
  hidden ones included), whether the name is visible or not.
- **Listings list visible objects only**: `duckdb_databases`, `duckdb_schemas`, `duckdb_tables`, `duckdb_views`,
  `duckdb_columns`, `duckdb_indexes`, `duckdb_constraints`, `duckdb_sequences`, `duckdb_types`, `duckdb_functions`,
  `duckdb_triggers`, `duckdb_dependencies` and what is built on them (`information_schema`, `SHOW TABLES`,
  `SHOW DATABASES`) keep a row only when every object it names is visible, inside a secure view. `duckdb_functions`
  names schemas without their parents: where a hidden schema nested in another has the name of a visible schema, the
  functions of the visible one are listed but for those that have the name of a function of the hidden one. Table
  functions that take a name (`pragma_table_info`, `pragma_show`) or a catalog (`ducklake_settings`, `pragma_metadata_info`, ...) fail
  on a hidden one as on a missing one; `ducklake_snapshots` and `ducklake_options` need the whole catalog to be
  visible, as they name schemas and tables; `duckdb_types` gives the oids of built-in types over the visible rows,
  as it would if the hidden catalogs didn't exist; those that would
  tell about hidden objects (`duckdb_approx_database_count`, `duckdb_temporary_files`, `duckdb_external_file_cache`,
  `duckdb_secrets`) are refused. `access_policies_function_rules()` lists how `visible` applies to each table function
  (`visible_rule`).
- **Policies still read hidden tables**: masks and row filters are bound on their own, so a filter keeps reading a
  hidden ACL table. A view of the host that reads a hidden table fails when used, as if the table had been dropped.
- **DDL**: creating in a hidden schema or catalog fails as in a missing one. Creating (a table, view, macro, sequence,
  type, index), and renaming, in a partly visible schema is refused, since the new object would be hidden from its own
  creator; so is `CREATE SCHEMA` in a catalog that is not listed. In a fully visible schema and in `temp`, DDL works and
  the new object is visible. The definitions of views and tables (their queries, column types, defaults, checks,
  generated columns and foreign keys) fail on hidden names as on missing ones, whatever else is wrong in the
  definition; a hidden name in a part that DuckDB doesn't bind (a CTE that isn't used, a view `WITH (defer_binding)`)
  is stored as it is written, as a missing one is, and so is one in the body of a macro, which DuckDB keeps when a
  function it calls is missing: the view or the macro fails when it is used, at the same position.
  `DROP ... CASCADE` is refused unless
  the catalog is listed, as it could drop objects that are not visible. `CREATE MACRO` is refused when
  `enable_macro_dependencies` is on, as DuckDB then binds its body without the check. The types, defaults and `USING`
  conversions of `ALTER TABLE` fail on hidden names as on missing ones, and `ALTER ... IF EXISTS` of a hidden object
  does nothing, as for a missing one. What DuckDB looks up only when the statement runs fails then on a hidden name
  as on a missing one (the owner of `ALTER SEQUENCE ... OWNED BY`, the schema of `DROP SCHEMA` and `ALTER SCHEMA`,
  the parents of a new schema, what `ALTER TABLE` adds): `EXPLAIN` plans the statement, and `EXPLAIN ANALYZE` fails.
  `DROP TRIGGER` is refused for any table, hidden or not.
- **Dependencies on hidden objects are refused, not named**: DuckDB's error for a `DROP` or `ALTER` of an object that
  another object depends on names that object, so a `DROP` or `ALTER` of a visible object that a hidden one depends on
  (a sequence in the default of a hidden table, a type of its column, a table it references) is refused instead.
  DuckDB's error for a `DROP SCHEMA` of a schema that isn't empty names an entry in it, so a `DROP SCHEMA` of a schema
  with a hidden entry (a partly visible schema, or one with a nested schema) is refused too.
  `DELETE` and `UPDATE` of a table that a foreign key links to a hidden table are refused too, since the foreign key
  check would tell about its rows; `INSERT` into the referenced table is allowed. The refusal itself tells that some
  hidden object depends on the visible one.
- **The current schema stays visible**: `USE`, `SET schema` and `SET search_path` fail on a hidden catalog or schema
  as on a missing one, and a `CREATE` or `DROP` of a visibility policy that hides the connection's current schema or an
  entry of its search path is refused. A host that sets `visible` on a fresh connection whose current schema is
  `memory.main` and doesn't list it runs `USE` first. `RESET schema` and `RESET search_path` are refused when the
  default schema they would go back to is hidden.
- **Types named in strings**: the types that functions take as strings (`columns`, `types` and `hive_types` of
  `read_csv`, `columns` of `read_json`, the structure of `json_transform` and `from_json`, `schema` of
  `read_parquet`, `SHREDDING` of `COPY`, `to_aggregate_state`, ...) fail on a hidden type as on a missing one, at the
  same position, since every one of them goes through DuckDB's parser of type strings, which the extension wraps.
  `make_type('name')`, which looks the type up by name on its own, is checked the same way.
- **Sequences named in strings**: `nextval`, `currval` and `setval` check the sequence they are given wherever DuckDB
  binds the call, also where it uses a binder of its own (a parameter of `EXECUTE`, an argument of a `PRAGMA`, the
  expression of an index): a hidden sequence fails as a missing one there too, and is neither read nor advanced.
- **A catalog and a schema of the same name**: DuckDB fails on `x.t` as ambiguous when `x` is both an attached catalog
  and a schema, and takes `x` for the catalog in `x.s.t`. When only one of the two is visible the name resolves to it
  (`x.s.t` is the table of the schema `s` nested in the schema `x` when the catalog `x` is hidden), and when neither
  is it fails as for a missing schema, so the error doesn't tell that the hidden one exists. This holds for tables,
  functions, types (also in strings and in `make_type`), the sequences of `nextval`, `currval` and `setval`, the
  tables that `pragma_table_info`, `query` and `query_table` take as strings, the targets of `CREATE`, `ALTER`,
  `DROP`, `INSERT`, `UPDATE`, `DELETE` and `COPY`, `USE`, `SET schema` and `SET search_path` (`USE x` is the
  visible catalog `x` when the schema `x` is hidden), prepared statements and the bodies of macros. See below for
  the two cases left.
- **Hidden names are replaced by names that can't be guessed**: the name of a missing object that stands for a hidden
  one while DuckDB binds the statement has 128 random bits, drawn for each name, so a statement can neither write
  that name itself nor create a temporary object that has it.
- **Refused writes don't name the policies**: a write to a protected table is refused with
  `is refused: policies protect the table`, without the names of the masks and row filters.
- **The policies are not readable**: `duckdb_access_policies()` is refused, since the policies name the objects that
  row filters read and that `visible` lists. `EXPLAIN` shows which kinds of policies
  apply to a table, without their names.
- **Errors of the extension don't name hidden catalogs**: a path in the data of a hidden DuckLake catalog is refused
  as `in the data of an attached DuckLake catalog`.

What `visible` doesn't hide:

- **Definitions of visible objects show the names they use**: the SQL of a visible view (`duckdb_views().sql`), the
  body of a macro, a `REFERENCES` clause, a default (`nextval('seq')`), a check, the type of a column. List only
  objects whose definitions name visible objects.
- **An unqualified name that resolves to a hidden object** earlier on the search path fails, instead of falling
  through to a visible object of the same name later on the path.
- **The labels of a hidden enum that a visible view or macro of the host pivots on**: DuckDB looks the enum of
  `PIVOT ... IN <enum>` up by its name, outside the lookups that the extension hides entries from. A statement of the
  session that names a hidden enum there fails as for a missing one, but a view or a table macro of the host that
  does so is bound by DuckDB on its own, and the labels of the enum are its columns.
- **The order of the keys of some JSON errors**: with `errors_as_json`, the error of a hidden name that a table
  function looks up and locates on its own call (`PRAGMA table_info('t')`, `query('DESCRIBE t')`) has the keys of
  the error of a missing one, with the same values, but writes `location` before `position`.
- **Estimates of visible tables** (`estimated_size`, the cardinalities of `EXPLAIN`) are unchanged.
- **Oids**: the oids of visible objects (`database_oid`, `schema_oid`, `table_oid`, ...) are DuckDB's, so the gaps
  between them tell that objects were created that the connection doesn't see.
- **Memory and storage of the process**: `duckdb_memory()` and the `memory_usage` of `pragma_database_size()` count
  the memory of every catalog, hidden ones included.
- **Timing**: a statement on hidden objects doesn't take the time it would take on missing ones.
- **The arguments of a PRAGMA**: DuckDB binds and evaluates them before any extension sees the statement, so a hidden
  scalar macro or type named there is found, and its value on constants can show in the result or the error
  (`PRAGMA table_info(lake.private.m('x'))`). The error of a missing macro or type named there keeps DuckDB's
  suggestions, which can name a hidden macro, type or catalog (`PRAGMA table_info(1::lake.private.moo)` suggests
  `mood`). PRAGMA values can't contain subqueries, so no table is read this way, and sequences are checked there
  (see above). Don't rely on `visible` to keep the names and definitions of macros and types secret from a session
  that can run a PRAGMA with arguments that aren't constants; a host can refuse those.
- **A visible macro of the host that calls a hidden one, in the parameters of `EXECUTE` and the expressions of an
  index**: DuckDB binds both with a binder of its own. The names that the statement writes there are checked, but
  the body of a visible macro is not, so `EXECUTE p(visible_macro(1))` and `CREATE INDEX ... ((visible_macro(x)))`
  run a hidden macro that the body calls, where `SELECT visible_macro(1)` fails as for a missing one, and an error
  can print the expanded body. Neither can contain a subquery, so no table is read this way. List only macros whose
  bodies name visible objects (see the first point).
- **A catalog and a schema of the same name, in two places**: DuckDB resolves `x.t`, where `x` can be a schema or a
  catalog, with a lookup of attached databases that no extension can intercept (`Binder::BindSchemaOrCatalog`), and
  fails with `Ambiguous reference to catalog or schema "x"` when both exist. The extension rewrites such names before
  DuckDB binds them (see above), except where it can't: in the definition of a view, since DuckDB removes the catalog
  of the view from the names of its definition (`CREATE VIEW memory.s.v AS SELECT * FROM x.t`, and reading a view of
  the host defined that way; with `x.s.t` there, the table is looked up in the hidden catalog `x` and fails as the
  table of a missing schema, also where the visible schema `x.s` has a table `t`), and in `SHOW TABLES FROM x` when
  the catalog `x` is visible and the schema `x` is hidden. There the
  error tells that a catalog or a schema `x` exists that the connection doesn't see (not what is in it). Don't give
  a hidden catalog the name of a schema, or a hidden schema the name of a catalog.
- **What the connection handle does outside SQL**: the extension checks statements. The calls of DuckDB's client APIs
  that read the catalog without a statement (`duckdb_table_description_create` and `duckdb_appender_create` of the C
  API, `Connection::TableInfo` and `Appender` of the C++ API, and what client libraries build on them) find hidden
  tables and give their columns; the rows an appender adds to a protected table are refused when it flushes. Hand the
  principal a way to run SQL, never the connection handle itself.
- **Side channels of DuckLake**: `ducklake_current_snapshot()` gives the id of the latest snapshot, which counts the
  commits to hidden tables too. A path inside the file of a hidden attached database is refused (`in the file of an
  attached database`), where a path that doesn't exist is just not found: it tells that the file is attached, which a
  principal who can name the file's path mostly knows.
- **Metadata that can't be read**: a transaction that changed the schema of a DuckLake catalog can't read its metadata
  until it commits (see the limitations below), so in a catalog that is not listed whole, the tables and views that
  `visible` selects by tag or by name are hidden until then, except in fully visible schemas.

## Functions in policies

A policy must give the same result for the same row whatever the session does, so its SQL can't call a built-in
function whose value the session can change or that changes from one call to the next. Every overload of every
function it calls is checked when the policy is created, and a function the policy calls that isn't a built-in one is
refused then. Each time a policy is applied, every function, macro and type that binding it resolves is checked
again, also in the bodies of built-in macros: it must be a built-in one, so a macro the user creates can't stand in
for a function they call (a temporary `string_split` for `split_part`). For the same reason a row filter can't read
views: a view resolves the names in its body through the session, where a temporary table or the search path could
change them.

| Functions | Handling |
|---|---|
| volatile (`random`, `uuid`, `nextval`, `current_query`, ...) | refused, except `error()`, which is volatile because it raises an error, not because its value changes |
| depending on the session (`getvariable`, `current_setting`, `current_schema`, `current_database`, ...) | refused, except the `access_policies_*` functions |
| date and time (`now()`, `current_date`, `date_part`, ...) | allowed: they depend on the time of the query and on `TimeZone` and `Calendar`, which a session with policies can't change |
| `getenv` | refused: it reads the environment of the process |

## Writes and DDL

A table that a mask or row filter of the session matches is read-only for that session:

```sql
INSERT INTO lake.customers
VALUES (5, 'Eve Moreau', 'eve@mail.fr', NULL, 'FR', 'free');
-- Permission Error: access_policies: INSERT on table lake.main.customers is
-- refused: the table is protected by "pii", "own_country"
```

With `visible`, where the policies are not readable, the refusal doesn't name them
(`is refused: policies protect the table`).

Refused on it: `INSERT` (also `BY NAME` and `ON CONFLICT`), `UPDATE`, `DELETE`, `MERGE`, `TRUNCATE`, `COPY ... FROM`,
every `ALTER TABLE` (renames included), `COMMENT ON` (also of its indexes), `CREATE INDEX`, `DROP` (also `IF EXISTS`,
and `DROP INDEX` of its indexes), any `DROP ... CASCADE` in its catalog (CASCADE follows dependencies such as a
sequence in a default or a type of a column, across schemas), `CREATE OR REPLACE`, and foreign keys that reference it
(`CREATE TABLE probe(x VARCHAR REFERENCES people(email))` would tell, value by value, what the column holds).

Tables no policy matches stay writable: `CREATE TABLE memory.copy AS SELECT * FROM lake.users` works, and the copy
holds masked values.

A table that a foreign key links to a protected table, either way, is read-only too for `INSERT`, `UPDATE`, `DELETE`,
`MERGE` and `COPY ... FROM`, even when the key was made before the policies were set: whether an insert into the
referencing table succeeds tells whether a hidden row holds the key, and whether a delete from the referenced table
succeeds tells whether a hidden row references it.

## Closing the other paths to the data

In a session with at least one policy, locked or not (a session without policies is not restricted):

- **DuckLake functions** that return rows, change history, data files or statistics of tables, or that change data,
  are refused (see [the table below](#ducklake-functions)).
- **The metadata catalogs** `__ducklake_metadata_*` are refused, for reads and writes, however they are named
  (qualified, through `USE`, `query_table()`). They hold column statistics, inlined rows and the tags themselves. The
  extension and DuckLake read them through connections of their own, so DuckLake tables keep working. A catalog named
  by `METADATA_CATALOG`, or that holds a `ducklake_snapshot` table, is a metadata catalog too. A metadata catalog or
  schema named only in a `ducklake` secret is not recorded with the DuckLake catalog, so the extension can't read its
  tags, and its tables are refused: give `METADATA_CATALOG` and `METADATA_SCHEMA` to `ATTACH` instead.
- **Files of attached databases.** File-reading table functions (`read_parquet`, `parquet_scan`, `read_csv*`,
  `read_json*`, `read_blob`, `read_text`, `glob`, `parquet_metadata`, `parquet_schema`, `sniff_csv`, `read_duckdb`,
  replacement scans such as `FROM 'file.parquet'`, and any other table function given a path) and `COPY ... TO/FROM`
  are refused on a path that holds the data of an attached DuckLake catalog: under its data path, and the schemas,
  tables, data files and delete files that its metadata records at absolute paths elsewhere (such as files registered
  with `ducklake_add_data_files`). They are refused on the file of any attached database too, and on its write-ahead
  log files (DuckDB's `.wal`, SQLite's `-wal`, `-shm` and `-journal`). So is a directory above a closed path, since
  directories are read and written recursively.
  - Paths are normalized before the check: file URLs (`file:/`, `file://`, `file://localhost/`), relative paths (also
    against `file_search_path`), `./`, `..`, doubled slashes, case and symbolic links. A path is checked as DuckDB
    opens it, and as read more loosely (surrounding whitespace, backslashes, a scheme that no file system is loaded
    for).
  - A glob is refused when it could match a closed path, and when a file it matches is one: the glob is expanded for
    the check, so symbolic links in the components it matches are followed.
  - On macOS, the path that the system gives for a file is checked too, since a file has names there that are not
    symbolic links: the firmlink of its volume (`/System/Volumes/Data/...`), an open descriptor (`/dev/fd/3`).
  - A path computed at run time (not a constant) is refused for `COPY`; for table functions DuckDB folds it before the
    bind.
  - Paths must be given as `VARCHAR` (or lists, structs and maps of them): an argument of a type that the check can't
    read as text, such as `VARIANT` or `BLOB`, is refused.
- **Every table and pragma function is classified.** Each one is allowed, allowed once the paths it is given are
  checked, or refused; a function the extension doesn't know (one that a later version of DuckDB or another extension
  adds) is refused. Scalar functions are allowed, except the ones listed as refused: `json_serialize_plan`, since with
  `optimize := true` it returns the optimized plan inside the boundary of protected tables, which statistics over every
  row (hidden ones included) shape; and, with `visible`, `index_key`, which looks up the table it is given on its own
  and tells whether it exists, with the names of its indexes. `SELECT * FROM access_policies_function_rules()` lists
  the classification and the reason for each refusal. The scalar functions of the build were each reviewed for such
  lookups: the tests fail on one that wasn't (see [docs/UPDATING.md](docs/UPDATING.md)).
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
  which credentials files are read and written), and statements added by parser extensions other than the policy
  statements. `DROP` of an entry kind the extension doesn't know is refused.
- **Core functions** that read storage directly: `pragma_storage_info` / `PRAGMA storage_info` (minimum and maximum of
  every segment), `duckdb_table_sample` and `seq_scan`.
- **`PRAGMA disable_checkpoint_on_shutdown` and `PRAGMA enable_checkpoint_on_shutdown`**: they change the
  configuration of the database for every connection.
- **Turning optimizers off** (`SET SESSION enable_optimizer = false`, or `disabled_optimizers` set globally by another
  connection) changes nothing: the policies are applied when the query is planned, before the optimizer runs.

### DuckLake functions

Every function that DuckLake registers, and how the extension handles it:

| Function | Kind | Handling |
|---|---|---|
| `ducklake_snapshots` | table | allowed: snapshot ids, times, authors and the names of changed objects |
| `ducklake_current_snapshot`, `ducklake_last_committed_snapshot` | table | allowed: a snapshot id |
| `ducklake_settings` | table | allowed: catalog type and data path (the data path itself stays closed) |
| `ducklake_options` | table | allowed: the catalog's options; with `visible`, only when the whole catalog is visible, as it names the schemas and tables that options are set for |
| `ducklake_set_commit_message` | table | allowed: sets the message of the transaction's next commit |
| `ducklake_tags` | table | allowed: the names of snapshot tags and the snapshot ids they name (Altertable's DuckLake fork) |
| `ducklake_scan` | table | refused: reads table rows without the policies |
| `ducklake_table_insertions`, `ducklake_table_deletions` | table | refused: rows of the table's change history |
| `ducklake_table_changes` | table macro | refused through the two functions above, which it expands to |
| `ducklake_list_files`, `ducklake_table_info` | table | refused: data files of tables |
| `ducklake_add_data_files` | table | refused: adds files to a table |
| `ducklake_merge_adjacent_files`, `ducklake_rewrite_data_files`, `ducklake_cleanup_old_files`, `ducklake_delete_orphaned_files`, `ducklake_expire_snapshots`, `ducklake_flush_inlined_data` | table | refused: rewrite or remove data |
| `ducklake_set_option` | table | refused: can change the data path |
| `ducklake_commit` | table | refused: commits to the metadata directly |
| `ducklake_create_tag`, `ducklake_replace_tag`, `ducklake_drop_tag` | table | refused: change the snapshot tags (Altertable's DuckLake fork) |
| any other `ducklake_*` table function | table | refused: not known to be safe (forks and later versions) |
| `murmur3_32` | scalar | allowed: a hash of its argument, which goes through the masks |
| `ducklake_unreadable_macro_default` | scalar | allowed: raises an error about a macro default |
| `ducklake` secret type | secret | refused through `CREATE SECRET`; `ATTACH`, the only statement that uses it, is refused |

Table functions are guarded by wrapping their bind callbacks in the catalog when the extension loads, and again when
any other extension loads, so functions copied by other extensions (DuckLake copies `parquet_scan`) are guarded too. A
check after binding catches any table function scan the wrapping missed.

## How it works

The extension works inside DuckDB's planner, through the two hooks of a planner extension: one before a statement is
bound, one after. A connection without policies goes through both hooks untouched. For a connection with policies:

1. **Before binding**, the statements refused outright (`ATTACH`, `LOAD`, `CREATE SECRET`, ...) are stopped, and the
   paths of `COPY` are checked.
2. **After binding, before the optimizer runs**, the extension walks the bound plan, subqueries in expressions
   included. It refuses writes and DDL on protected tables, and finds the policies of every table the plan scans (for
   a DuckLake table, with the [tags query](#metadata-queries)).
3. **Each scan of a protected table is replaced** by a plan that applies its policies, inside a secure view:

   ```text
   Secure View   access_policies: lake.main.customers (row filters: ...; masks: ...)
   └─ Projection the columns the query reads, each through its mask if it has one
      └─ Filter  the row filters of the table, combined with AND
         └─ Scan lake.main.customers, every column (only when the table has row filters)
   ```

   The row filters are bound on their own (see [the filter is bound on its own](#the-filter-is-bound-on-its-own)).
   The tables their subqueries read are then protected the same way, one level at a time, until no level reads a
   protected table. A scan that reads no masked column of a table that only masks protect is left as it is.
4. **The optimizer runs** on that plan, as on any other.

### The secure view

The boundary is `LogicalSecureView`, the plan operator of DuckDB's `CREATE SECURE VIEW`. It returns the rows of the
plan inside it unchanged, and only restricts what the optimizer may do across it. That is what keeps the rest of the
query, the user's SQL, from observing what the policies hide:

- **Filters of the query are pushed in only where that can't be observed.** A filter that can't fail goes down to the
  scan, so `WHERE id = 3` still uses the scan's filters and zone maps. A filter that can raise an error or has side
  effects (`error()`, a `CAST` that can fail, a division) is wrapped in a barrier: it is never moved below an operator
  inside the view that removes rows, and always runs after the filters it ends up next to. It never runs on a hidden
  row, or on a real value that a mask replaces.
- **Join filters** that DuckDB builds from one side of a join cross the boundary too: they can't fail, since a cast
  that could is made a `TRY_CAST` that keeps the rows it can't convert.
- **Statistics cross it only when it emits every row it reads**, which is the case for a table that only masks
  protect, and then only those of the columns it emits: the masked values. For a table with row filters, neither the
  statistics of its columns nor the number of rows that pass the filters reach the plan outside, so neither
  `stats()` nor the optimizer can learn anything from hidden rows.
- **The boundary stays in place** even when the optimizer finds that the plan inside it returns no rows: the plan
  outside never depends on what is inside.
- **Columns that neither the query nor the row filters use are removed** through it, as through any projection.
- **EXPLAIN shows the boundary, not what is inside it**, with the filters of the query that were pushed in (see
  [EXPLAIN](#explain)).

Both are part of DuckDB: secure views since v2.0.0, and the hook before binding since v2.0.1.

## EXPLAIN

A protected table shows up as a secure-view boundary named after the table, its row filters and the masks applied,
with the filters of the query pushed into it. It shows neither the plan inside the boundary nor the SQL of the
policies:

```sql
EXPLAIN SELECT name, email FROM lake.customers WHERE id = 3;
```

```text
╭─ Secure View ────────────────────────────────────────────────────────────────────────────╮
│ View:                                                                                    │
│ access_policies: lake.main.customers (row filters: "own_country"; masks: "pii" on email) │
│ Filters: id = 3                                                                          │
│ ~4 rows                                                                                  │
╰──────────────────────────────────────────────────────────────────────────────────────────╯
```

With `visible`, the boundary names the table and the kinds of policies that apply, not their names
(`access_policies: lake.main.customers (row filters; masks on email)`): the policies are not readable.

## Performance

- **No overhead without policies.** A connection without policies, locked or not, runs no extra query and gets the
  same plans as without the extension.
- **Plain plans when nothing matches.** A table no policy matches, and a query that reads no masked column of a table
  that only masks protect, get the same plan as without the extension. For a DuckLake table, telling that still takes
  the [tags query](#metadata-queries).
- **Pushdown still works.** The boundary is a [secure view](#the-secure-view): filters of the query that can't throw
  are pushed through it to the scan (`WHERE id = 1` still uses the scan's filters and zone maps); filters that could
  throw run after the row filters, so they never see rows or values they shouldn't. Since EXPLAIN hides what is inside
  the boundary, the pushed filters show on the boundary.
- **Statistics of tables with row filters don't cross the boundary**, so they can't leak through `stats()` or through
  plans. For a table that only masks protect, only the statistics of the masked values do.
- **`visible` costs a copy of each statement**, taken to locate the errors of hidden names, and reads the tags of each
  DuckLake catalog at most once per statement, when a `tag` selector applies to it. A statement that fails on a
  catalog name is bound a second time, to raise DuckDB's error without suggestions.
- **Only the columns used are read.** A filtered table's scan is given every column, so that filters can use any of
  them; the optimizer removes the ones that neither the filters nor the query use (with the optimizer off, every
  column is read).

### Metadata queries

The extension reads DuckLake's metadata through a connection of its own, one per connection with policies. That
connection is opened the first time it is needed, and pins its search path then (one `SET SESSION`, which
`lock_configuration` allows); its SQL spells out collations and sort orders, so global settings don't change it. Nothing
read from the metadata is kept from one statement to the next, so that a tag changed by another connection applies to
the next statement.

A connection with policies runs, for each statement:

| The statement | Queries to the metadata |
|---|---|
| reads or writes no DuckLake table | none |
| reads DuckLake tables | one **tags query** per DuckLake catalog that a policy can match, for every table the statement reads in it (a table read twice counts once) |
| has row filters whose subqueries read DuckLake tables | one more tags query per catalog for each level: the tables the statement reads first, then the tables their filters read, and so on |
| writes to a DuckLake table (`INSERT`, `UPDATE`, DDL, ...) | the tags query, to tell whether the table is protected (and the tables that foreign keys link to it) |
| `PREPARE`, then `EXECUTE` | `PREPARE` as above, and every `EXECUTE` again, since prepared statements are bound again each time they run |
| gives a path to a file function, `COPY` or `profiling_output` | two **path queries** per attached DuckLake catalog, once per statement however many paths it gives: the catalog's data path (`ducklake_settings`), and the absolute paths its metadata records |

A policy can match a catalog when it is a mask without `IN` (any DuckLake catalog), or when its `IN` or `ON` names
that catalog. When every mask has an `IN`, catalogs that no policy names are never queried.

With `visible`, a statement also runs one **entries query** per DuckLake catalog that is partly visible or that a
`tag` selector can select from, the first time it resolves a name or lists objects in it: the tables and views the
transaction sees, with their names and tags at the latest snapshot. A read `AT (...)` of a table that is not in a fully
visible schema runs one more tags query for it, when its name is resolved. Catalogs listed whole are never queried for
`visible`.

The tags query is one SQL statement over the metadata tables of the catalog (`ducklake_snapshot`, `ducklake_schema`,
`ducklake_table`, `ducklake_column` and `ducklake_column_tag`). On a metadata catalog stored in a local
DuckDB file, it adds about 13 ms to each statement that reads a DuckLake table, whether a tag matches or not. That
barely changes with the size of the catalog (measured from 2 to 6,000 snapshots and 20,000 columns). With a metadata
catalog on a remote database (PostgreSQL, MySQL), each query is also a round trip to it.

DuckLake's own metadata reads don't change, except for the tables that row filters read, which DuckLake reads like any
other table.

## Failing closed

The query fails rather than returning unprotected data when:

- a mask doesn't bind or doesn't cast (for example after the column's type changed), or matches a generated column;
- a row filter doesn't bind (for example after a column it uses was dropped), reads its own table, or fails when it
  runs (without the message of the error, which could quote a value);
- a mask fails when it runs (without the message of the error either);
- tags can't be read, or a DuckLake table or column can't be found in the metadata (for example time travel to a
  table or column that was dropped since), or the transaction changed the schema of the DuckLake catalog; with
  `visible`, the tables and views that can't be told apart are hidden;
- a query shape can't be checked (a `COPY` path that isn't constant, a `DROP` of an entry kind the extension doesn't
  know).

## Limitations

- **The policies are visible to the session** unless it has a visibility policy: `duckdb_access_policies()` lists them,
  including the SQL of masks and filters. Don't put secrets in them.
- **Only the data files and database files are closed.** Other files stay readable and writable; use
  `enable_external_access`, `allowed_directories` and `lock_configuration` on the host side for those.
- **Masks and filters can only call built-in functions**, not macros or functions of other catalogs, and not those
  that depend on the session or change from call to call. They don't depend on the principal: the host writes
  the principal's values into the policies it creates.
- **Tables that row filters read should not be writable by the session**: a filter such as
  `id IN (SELECT user_id FROM lake.main.acl ...)` trusts `lake.main.acl`. Protect such tables with a policy of the
  session (protected tables are read-only) or keep them in a catalog the session can't write.
- **Row filters can't use generated columns** (the scan doesn't read them), views, `WITH`, table functions or
  sampling; tables in their subqueries must be fully qualified.
- **DuckLake catalogs that a policy can match must be attached read-only**: while policies are set, the tables of
  such a catalog attached read-write are refused, writes to them included. A mask without `IN` can match every DuckLake
  catalog.
  With visibility policies, the tables and views of a DuckLake catalog attached read-write are never visible by tag,
  nor by name in a schema that is only partly visible: their metadata isn't read, so they are hidden, as missing ones.
- **A DuckLake table is found by its name at the snapshot the transaction reads**, as DuckLake's
  `ducklake_current_snapshot()` reports it, and its tags and names at the latest snapshot: a table renamed or replaced
  by another connection during the transaction keeps the policies of the table the transaction reads. Time travel to
  a table or column that no longer exists at the latest snapshot is refused.
- **Rows inlined by DuckLake** live in the metadata catalog, which is refused; DuckLake still reads them for queries
  on the table.
- **Table function guard capacity**: the extension guards up to 1024 distinct bind callbacks of each kind. If loading
  an extension registers more, connections with policies refuse every statement.
- **The number of rows of a table, hidden ones included, can be estimated**: `duckdb_tables().estimated_size` and the
  cardinality estimates of `EXPLAIN` come from the table's storage, not from what the filters let through (the
  `~4 rows` above). The virtual columns of a table (`rowid`; `file_row_number`, `filename` and `snapshot_id` in
  DuckLake) are returned as they are for the rows that the filters let through, so the gaps between them tell where
  the other rows are.
- **What a query costs depends on the rows that row filters hide.** The filters of the query that can't throw are
  pushed to the scan (see [performance](#performance)), where zone maps and file statistics skip data that can't
  match them. So the time a query takes, and the totals of a profile (`total_bytes_read` and the other `io` counters
  of `EXPLAIN (ANALYZE, FORMAT JSON)` and of `enable_profiling = 'json'`), tell whether a file or a row group has
  rows that could match, hidden ones included: a session can find the range of the values of a column that way, not
  the rows. A mask is not affected: the query's filters see masked values. Don't rely on row filters to keep the
  range of a column secret from a session that can time its queries.
- **Policy statements are not transactional**: a `CREATE` or `DROP` of a policy takes effect when it runs, and a
  `ROLLBACK` doesn't undo it. Policies live for the connection only: nothing is stored, and every new connection starts
  without any.
- **Prepared statements** are bound again on every `EXECUTE` while the connection has policies, so that tag and
  policy changes apply.
- **Views and view columns have no tags of their own**: a view is protected through the tables it reads.

## Development

```bash
# release build
GEN=ninja make

# every SQL test, with the optimizer on and off
make test

# a single test file, with the optimizer on, then off
./build/release/test/unittest test/sql/b_masking.test
./build/release/test/unittest test/sql/b_masking.test \
  --test-config test/configs/optimizer_off.json

# DuckDB code style (make format-fix to apply it)
make format-check

# clang-tidy (SDKROOT is only needed on macOS)
SDKROOT=$(xcrun --show-sdk-path) make tidy-check
```

Tests are [sqllogictest](https://duckdb.org/dev/sqllogictest/intro.html) files in `test/sql/`. `make test` runs each
of them twice: as is, then with `test/configs/optimizer_off.json`, which turns the optimizer off on every connection.
`test/sql/setup/visibility.test_template` creates the objects and the connection of the `visible` tests.
`test/sql/setup/ducklake_users.test_template` attaches a DuckLake catalog and prepares statements that tag and untag
columns by writing to its metadata tables.

| File | Covers |
|---|---|
| `a_configuration.test` | the policy statements: syntax, validation, `DROP`, the lock, `duckdb_access_policies()` |
| `b_masking.test`, `b_masking_policies.test` | masks: tags, column names, overloads, query shapes, time travel, renames, refusals |
| `c_row_filters.test`, `c_row_filters_policies.test` | row filters: tables, AND, filter before mask, hidden rows, subqueries, refusals |
| `d_writes.test` | writes and DDL on protected and unprotected tables; DuckLake catalogs a policy can match, attached read-write, refused |
| `e_closed_paths.test` | DuckLake functions, metadata catalogs, data files, statements, optimizer settings |
| `e_closed_path_aliases.test` | other names of a closed path: file URLs, symbolic links under a glob (through `test/links/tempdir`), paths as DuckDB reads them, firmlinks on macOS |
| `f_performance.test` | plain plans when nothing matches, EXPLAIN, pushdown |
| `g_concurrency.test` | connections with different policies (masked, filtered, unrestricted), and tag changes, at the same time |
| `h_snapshots.test` | tables resolved at the snapshot the transaction reads, renames, time zones of `AT (TIMESTAMP)` |
| `i_time_travel.test` | `AT (TIMESTAMP)` reads refused when the snapshot DuckLake reads can't be told |
| `j_metadata_connection.test` | macros, global settings and secrets don't change how the metadata is read |
| `k_visibility.test` | visibility policies: validation, the union of several, visible objects working, policies reading hidden tables |
| `k_visibility_lookups.test` | `visible`: every way to name a hidden object fails as for a missing one (each hidden case next to the same missing case), without suggestions |
| `k_visibility_listings.test` | `visible`: catalog listings and table functions |
| `k_visibility_ddl.test` | `visible`: DDL in hidden, partly visible and visible schemas, view and table definitions, `ALTER` |
| `k_visibility_session.test` | `visible`: `USE`, `SET schema`, `SET search_path`, `RESET` |
| `k_visibility_paths.test` | `visible`: names resolved only once bound (computed strings, macro parameters, types in strings), objects of the host that use hidden ones, listings however reached, plans, profiles and JSON errors |
| `k_visibility_names.test` | `visible`: what only looks like a hidden name keeps working (CTEs, aliases, fields, strings), no suggestions, statements on hidden catalogs, a catalog and a schema of the same name, replacement names that can't be guessed, `make_type` |
| `k_visibility_selectors.test` | `visible`: `TABLE` listing any kind of entry, objects created and renamed later, catalogs attached later, `system` and `temp` |
| `k_visibility_errors.test` | `visible`: statements with other errors too fail as they would without the hidden objects |
| `k_visibility_other_lookups.test` | `visible`: the lookups that the binder of the statement doesn't make: sequences in the parameters of `EXECUTE`, the arguments of `PRAGMA` and index expressions, `index_key`, the owner of `ALTER SEQUENCE ... OWNED BY`; every scalar function of the build is on the reviewed list |
| `k_visibility_writes.test` | `visible`: writes and DDL whose policies or dependents are hidden, `DROP SCHEMA` of a schema with hidden entries |
| `l_visibility_ducklake.test` | `visible` on DuckLake catalogs: tag selectors, DuckLake functions, transactions, data files, time travel and transactions to a table renamed since |
| `k_locked_configuration.test` | a host that locks the configuration: policies set, locked and enforced under `lock_configuration` |

The tests keep DuckLake's metadata in SQLite (vendored as the `sqlite_scanner` submodule), attached twice on the same
metadata: `lake_rw` read-write, where the setup and connections without policies write data and tags, and `lake`
read-only, which sessions with policies read. A DuckDB metadata file can't be attached twice in one database.

### Layout

| Path | Contents |
|---|---|
| `src/config/` | the policies: the `CREATE TEMP ... POLICY` statements and `duckdb_access_policies()`, checking the SQL of policies and what it may use from the catalog |
| `src/enforcement/` | the policies and lock of each connection, and applying them to each statement: finding the policies of each table, binding masks, wrapping scans in secure views, keeping values out of policy errors |
| `src/guards/` | what a connection with policies may not do: statements, writes and DDL, closed paths, the rules for table functions and settings |
| `src/ducklake/` | reading tags, ids and data paths from DuckLake's metadata, through a connection of its own |
| `src/common/` | error messages, and the `access_policies_*_rules()` listings |
| `src/extension/` | the extension's entry point |

See [docs/UPDATING.md](docs/UPDATING.md) for moving to new DuckDB and DuckLake versions.

## Contributing

Bug reports, questions and pull requests are welcome on
[GitHub](https://github.com/altertable-ai/duckdb-access_policies/issues). If you find a way to read data that a policy
should hide, please report it privately rather than in a public issue. A good bug report includes the policy
statements, the statements that set up the tables (and tags), and the query. Pull requests should come with
sqllogictest coverage for any behavior change (see [development](#development)) and pass `make format-check` and
`make tidy-check`.

## License

MIT, see [LICENSE](LICENSE).

---

Built by [Altertable](https://altertable.ai), the analytical database built for the AI era.
