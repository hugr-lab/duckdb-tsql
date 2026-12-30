"""The queries of pushdown_queries.sql over a door's tables through a linked server, compared with the same over SQL
Server's own. By hand: it needs a SQL Server that reaches the door.

    linked_pushdown.py <host> <port> <user> <the door's address for that server> <the door's login> [record]

The passwords are in TSQL_CLIENTS_PASSWORD (SQL Server) and TSQL_DOOR_PASSWORD. It makes the database tsql_pushdown and the
linked server tsql_pushdown on SQL Server and drops them. `record` writes the texts SQL Server pushes to pushdown.sql, for
pushdown.py; after it record the answers too: run.sh record."""

import html
import os
import re
import sys

import pymssql

from pushdown import DATABASE, DUCKDB_TABLES, answer, connect, drop_tsql_tables, make_tsql_tables, read

LINKED = "tsql_pushdown"
# a text of a nested loop has parameters: a value of the type of the column beside it
PARAMETERS = {"name": "N'row 5'", "code": "'C5'", "note": "'C5'", "created": "'2024-05-01'", "d": "'2024-05-01'"}
OPTIONS = {"rpc out": "true", "collation compatible": "true"}


def drop_linked(cursor):
    cursor.execute(
        f"IF EXISTS (SELECT 1 FROM sys.servers WHERE name = '{LINKED}') EXEC sp_dropserver '{LINKED}', 'droplogins'"
    )


def make_linked(cursor, door, login):
    drop_linked(cursor)
    cursor.execute(
        "EXEC sp_addlinkedserver @server = %s, @srvproduct = '', @provider = 'MSOLEDBSQL', @datasrc = %s, "
        "@provstr = 'Encrypt=yes;TrustServerCertificate=yes'",
        (LINKED, door),
    )
    cursor.execute(
        "EXEC sp_addlinkedsrvlogin %s, 'false', NULL, %s, %s", (LINKED, login, os.environ["TSQL_DOOR_PASSWORD"])
    )
    for option, value in OPTIONS.items():
        cursor.execute("EXEC sp_serveroption %s, %s, %s", (LINKED, option, value))
    for table in DUCKDB_TABLES:
        cursor.execute(f"DECLARE @text nvarchar(max) = %s; EXEC (@text) AT {LINKED}", ("QUACK " + table,))


def over(query, server=""):
    schema = "main" if server else "dbo"  # DuckDB's own, or that of SQL Server's copy
    for table in ("t1", "t2"):
        query = re.sub(rf"\b{table.upper()}\b", f"{server}{DATABASE}.{schema}.{table}", query)
    return query


def pushed(cursor, query):
    cursor.execute("SET SHOWPLAN_XML ON")
    try:
        cursor.execute(query)
        plan = "".join(row[0] for row in cursor.fetchall())
    finally:
        cursor.execute("SET SHOWPLAN_XML OFF")
    for text in re.findall(r'RemoteQuery="([^"]*)"', plan):
        text = re.sub(r"\s+", " ", html.unescape(text)).strip()
        parts = text.split("?")
        for i in range(len(parts) - 1):
            column = re.search(r'"(\w+)"[^"]*(?:=|<|>)\s*$', parts[i]) or re.match(
                r'\s*(?:=|<|>)[^"]*"\w+"\."(\w+)"', parts[i + 1]
            )
            parts[i] += PARAMETERS.get(column.group(1) if column else "", "5")
        yield "".join(parts)


def compare(cursor, queries):
    """The number of queries whose answers differ, and of those that SQL Server refuses over its own tables too."""
    failed = refused = 0
    for query in queries:
        results = []
        for server in ("", LINKED + "."):
            try:
                results.append(answer(cursor, over(query, server)))
            except pymssql.Error as ex:
                results.append((f"error {ex.args[0]}", [str(ex.args[-1])[:200]]))
                cursor = connect().cursor()
        refused += results[0][0][:5] == "error"
        if results[0] == results[1]:
            continue
        failed += 1
        own, linked = (set(rows) for _, rows in results)
        print("DIFFERS", query)
        print("  " + " / ".join(f"{types}, {len(rows)} rows" for types, rows in results))
        print(f"  {sorted(own - linked)[:2]} / {sorted(linked - own)[:2]}")
    return failed, refused


def main():
    cursor = connect().cursor()
    queries = read("pushdown_queries.sql")
    try:
        make_tsql_tables(cursor)
        make_linked(cursor, *sys.argv[4:6])
        if sys.argv[6:] == ["record"]:
            texts = dict.fromkeys(text for query in queries for text in pushed(cursor, over(query, LINKED + ".")))
            path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "pushdown.sql")
            with open(path, "w", encoding="utf-8") as file:
                file.write(
                    "-- What SQL Server pushes for pushdown_queries.sql: written by linked_pushdown.py ... record\n"
                )
                file.write("".join(text + "\n" for text in texts))
            print(f"linked_pushdown: {len(texts)} texts of {len(queries)} queries")
            return 0
        failed, refused = compare(cursor, queries)
        if refused:
            print(f"{refused} queries are none of this SQL Server's")
        print(
            f"linked_pushdown: {failed} of {len(queries)} differ" if failed else f"linked_pushdown: ok, {len(queries)}"
        )
        return 1 if failed else 0
    finally:
        cursor = connect().cursor()
        drop_linked(cursor)
        drop_tsql_tables(cursor)


if __name__ == "__main__":
    sys.exit(main())
