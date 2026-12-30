# Feature specs

We keep one **lightweight spec per feature** here. This is deliberately *not* full spec-kit — no
plan/tasks/constitution machinery, no generated branches. Just a short, honest document per feature
so design decisions are written down and reviewable.

## Layout

Each feature is a numbered folder holding its `spec.md` (plus any feature-local assets):

```text
specs/
  TEMPLATE.md
  001-tsql-extension/
    spec.md
  002-<slug>/
    spec.md
```

## Process

1. **Design first.** Research lives in a local, un-committed `design/` folder, in Russian. What reaches this folder is the
   decision, not the search for it.
2. **Write the spec** in English: create `specs/NNN-slug/spec.md` from `TEMPLATE.md`, where `NNN` is the next zero-padded
   number and `slug` is a short kebab-case name, and add its row to the index. Fill in the problem, the design, and how it will
   be tested. The status is `draft`.
3. **The owner accepts it** - `accepted` - before any code of the feature is written.
4. **Implement with tests.** Prefer sqllogictest (`test/sql/`); add C++ tests only where SQL cannot express it. A large
   feature is split into steps, one pull request each, listed in the spec and marked **done** as they land.
5. **Keep the spec current.** When the design shifts during implementation, update the spec in the same pull request. Set
   `implemented` when the last step lands.
6. **Supersede, don't rewrite history.** If a later feature reverses a decision, add a new spec and mark the old one
   `superseded by NNN`.

A fix or a small change needs no spec of its own: it updates the spec whose behaviour it changes.

## What a spec is

- **Is**: the problem, the chosen design and why, what is deliberately left out, the security implications, the tests that
  prove it, the alternatives considered. Known differences and limits are stated, not implied.
- **Isn't**: a diary, a list of tasks, or a reference manual.
- It stands on its own: a reader without `design/` misses nothing. Measured facts say how they were measured.

## Index

| Spec | Title | Status |
| --- | --- | --- |
| [001](001-tsql-extension/spec.md) | the tsql extension: a T-SQL dialect and a TDS door, on its own or under acl | accepted |
| [002](002-tds-door/spec.md) | the TDS door: logins, sessions, batches and parameters | implemented |
| [003](003-varchar-length/spec.md) | varchar(n): the length of text | implemented |
| [004](004-tsql-statement/spec.md) | the TSQL statement: T-SQL is read by the PEG grammars only | accepted |
| [005](005-quack/spec.md) | QUACK: DuckDB's own SQL through the door | implemented |
| [006](006-linked-server-metadata/spec.md) | metadata for a linked server: four-part names, schemas | implemented |
| [007](007-pushdown/spec.md) | the queries a linked server pushes: aggregates, text types, `uniqueidentifier` | implemented |
| [008](008-linked-server-tree/spec.md) | a linked server in SSMS, nested schemas, Elastic Query | accepted |
| [009](009-conversions/spec.md) | conversions as SQL Server does them: whole numbers, texts, the precision of times | implemented |
| [010](010-memory/spec.md) | the door's memory and speed, and the places for a platform's queue and metrics | implemented |
| [011](011-platform-sign-in/spec.md) | a platform signs clients in: acl's users and Entra tokens | accepted |
| [012](012-embedding/spec.md) | tsql built into another extension: duckdb-acl, hugr-node | accepted |
| [013](013-platform-runs/spec.md) | the contract with a platform, versions 5 and 6: which request runs where, cancels, a door that may not start | implemented |
| [014](014-certificates/spec.md) | a door takes a renewed certificate from its files, a secret or the platform | implemented |
| [015](015-sign-in-refusals/spec.md) | the contract with a platform, version 8: another resource group and a full node, for a front | implemented |
| [017](017-atomic/spec.md) | ATOMIC: a text that runs whole or not at all | implemented |
