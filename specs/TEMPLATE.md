# Spec NNN: <feature name>

- **Status**: draft | accepted | implemented | superseded by NNN
- **Date**: YYYY-MM-DD
- **Author**: <who>

## Summary

One paragraph: what this feature is and why, in plain language.

## Problem

What is missing or wrong today, and who is affected. Concrete examples of queries/workloads that do
not work yet.

## Design

The chosen approach. Cover, as applicable: the T-SQL surface (grammar, rewrites, functions), the TDS
messages handled and answered, the settings and hooks touched, what clients send (bench captures), and
version-pin implications.

## Enforcement & security

Fail-closed behavior, trust assumptions, what happens across a version mismatch.

## Testing

How it is proven: sqllogictest cases, C++ tests, bench scenarios with real clients (SQL Server linked server,
SSMS, sqlcmd, Elastic Query).

## Alternatives considered

Options rejected and why (briefly).

## Follow-ups
