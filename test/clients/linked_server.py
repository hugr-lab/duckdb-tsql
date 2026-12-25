"""A real SQL Server reads a door's tables by four-part names. By hand: it needs a SQL Server that reaches the door.

    linked_server.py <host> <port> <user> <the door's address for that server> <the door's login>

The passwords are in TSQL_CLIENTS_PASSWORD (SQL Server) and TSQL_DOOR_PASSWORD. Makes the linked server tsql_test and drops
it; in the door's DuckDB it attaches the databases tsql_test and tsql_test_other, in memory."""

import os
import sys
from decimal import Decimal

import pymssql

from common import server

SERVER = "tsql_test"
# type, value, what comes back; every one is asked for beside a NULL
TYPES = [
    ("BOOLEAN", "true", True),
    ("UTINYINT", "255", 255),
    ("TINYINT", "-128", -128),
    ("SMALLINT", "-5", -5),
    ("USMALLINT", "65535", 65535),
    ("INTEGER", "7", 7),
    ("UINTEGER", "4294967295", 4294967295),
    ("BIGINT", "-9223372036854775808", -9223372036854775808),
    ("UBIGINT", "18446744073709551615", Decimal(18446744073709551615)),
    ("HUGEINT", "5", Decimal(5)),
    ("DECIMAL(10,2)", "1.25", Decimal("1.25")),
    ("DECIMAL(38,6)", "2.5", Decimal("2.500000")),
    ("FLOAT", "1.5", 1.5),
    ("DOUBLE", "2.5", 2.5),
    ("DATE", "'2026-12-25'", "2026-12-25"),
    ("TIME", "'10:11:12.123456'", "10:11:12.123456"),
    ("TIMESTAMP", "'2026-12-25 10:11:12.123456'", "2026-12-25 10:11:12.123456"),
    ("TIMESTAMP_S", "'2026-12-25 10:11:12'", "2026-12-25 10:11:12"),
    ("TIMESTAMP_MS", "'2026-12-25 10:11:12.123'", "2026-12-25 10:11:12.123000"),
    ("TIMESTAMP_NS", "'2026-12-25 10:11:12.123456'", "2026-12-25 10:11:12.123456"),
    ("TIMESTAMPTZ", "'2026-12-25 10:11:12+00'", "2026-12-25 10:11:12+00:00"),
    ("UUID", "'6f9619ff-8b86-d011-b42d-00c04fc964ff'", "6f9619ff-8b86-d011-b42d-00c04fc964ff"),
    ("BLOB", "'\\x01\\x02'::BLOB", b"\x01\x02"),
    ("VARCHAR", "'текст'", "текст"),
    ("VARCHAR", "repeat('я', 20000)", "я" * 20000),
    ("MSSQL_VARCHAR(12)", "'привет'", "привет"),
    ("MSSQL_VARCHAR(8000)", "repeat('x', 8000)", "x" * 8000),
    ("TSQL_VARCHAR(5)", "'привет'", "пр"),
    ("TSQL_VARCHAR(8000)", "repeat('ж', 5000)", "ж" * 4000),
    ("TSQL_NVARCHAR(5)", "'привет'", "приве"),
    ("TSQL_NVARCHAR(4000)", "repeat('ж', 5000)", "ж" * 4000),
    ("INTEGER[]", "[1, 2]", "[1, 2]"),
    # not {'a': 1}: MSOLEDBSQL takes braces in EXEC ... AT for its own escapes
    ("STRUCT(a INTEGER)", "struct_pack(a := 1)", "{'a': 1}"),
    ("ENUM('a', 'b')", "'a'", "a"),
    ("INTERVAL", "INTERVAL 1 DAY", "1 day"),
]
PUSHED = (
    f"SELECT a.kind, COUNT(*) c FROM {SERVER}.tsql_test.dbo.t a "
    f"JOIN {SERVER}.tsql_test_other.dbo.u b ON a.id = b.id GROUP BY a.kind"
)

host, port, user, password = server()
door, login = sys.argv[4:6]
connection = pymssql.connect(server=host, port=port, user=user, password=password, autocommit=True, timeout=60)
cursor = connection.cursor()
failures = 0


def run(sql, *parameters):
    cursor.execute(sql, parameters or None)
    return cursor.fetchall() if cursor.description else []


def check(what, got, expected):
    global failures
    if got != expected:
        failures += 1
        print(f"FAILED {what}: {str(got)[:200]} instead of {str(expected)[:200]}")


def fails(sql, number):
    try:
        check(sql, run(sql), f"error {number}")
    except pymssql.Error as ex:
        check(sql, ex.args[0], number)


def at_door(sql):
    run("DECLARE @text nvarchar(max) = %s; EXEC (@text) AT " + SERVER, "QUACK " + sql)


def drop():
    run(f"IF EXISTS (SELECT 1 FROM sys.servers WHERE name = '{SERVER}') EXEC sp_dropserver '{SERVER}', 'droplogins'")


drop()
run(
    "EXEC sp_addlinkedserver @server = %s, @srvproduct = '', @provider = 'MSOLEDBSQL', @datasrc = %s, "
    "@provstr = 'Encrypt=Mandatory;TrustServerCertificate=yes'",
    SERVER,
    door,
)
try:
    run("EXEC sp_addlinkedsrvlogin %s, 'false', NULL, %s, %s", SERVER, login, os.environ["TSQL_DOOR_PASSWORD"])
    for option in ("rpc out", "collation compatible"):
        run("EXEC sp_serveroption %s, %s, 'true'", SERVER, option)
    for database in ("tsql_test", "tsql_test_other"):
        at_door(f"ATTACH OR REPLACE ':memory:' AS {database}")
    at_door("CREATE TABLE tsql_test.t AS SELECT range::INTEGER AS id, 'k' || range % 2 AS kind FROM range(1000)")
    at_door("CREATE VIEW tsql_test.v AS SELECT id FROM tsql_test.t WHERE id < 10")
    at_door("CREATE TABLE tsql_test_other.u AS SELECT range::INTEGER AS id FROM range(100)")

    check("a table", run(f"SELECT id, kind FROM {SERVER}.tsql_test.dbo.t WHERE id = 3"), [(3, "k1")])
    check("a view", run(f"SELECT COUNT(*) FROM {SERVER}.tsql_test.dbo.v"), [(10,)])
    check("text", run(f"SELECT COUNT(*) FROM {SERVER}.tsql_test.dbo.t WHERE kind = 'k1'"), [(500,)])
    check("two databases", sorted(run(PUSHED)), [("k0", 50), ("k1", 50)])
    run("SET SHOWPLAN_ALL ON")
    plan = [row[0] for row in run(PUSHED) if "Remote Query" in row[0]]
    run("SET SHOWPLAN_ALL OFF")
    check(
        "one text for the join and the aggregate",
        (len(plan), "GROUP BY" in plan[0] and "tsql_test_other" in plan[0]),
        (1, True),
    )
    fails(f"SELECT * FROM {SERVER}.tsql_test.dbo.nosuch", 7314)

    for number, (kind, value, expected) in enumerate(TYPES):
        try:
            at_door(
                f"CREATE TABLE tsql_test.k{number} AS SELECT 1 AS n, ({value})::{kind} AS x UNION ALL SELECT 2, NULL"
            )
            rows = run(f"SELECT x FROM {SERVER}.tsql_test.dbo.k{number} ORDER BY n")
            got = rows[0][0]
            check(kind, str(got) if isinstance(expected, str) else got, expected)
            check(kind + ", NULL", rows[1][0], None)
        except pymssql.Error as ex:
            check(kind, ex.args, expected)

    # the compiled plan of the same text is no longer right, and SQL Server compiles it again
    changing = f"EXEC sp_executesql N'SELECT * FROM {SERVER}.tsql_test_other.dbo.u WHERE id = 1'"
    check("before a change", run(changing), [(1,)])
    at_door("ALTER TABLE tsql_test_other.u ADD COLUMN more VARCHAR DEFAULT 'new'")
    check("after it", run(changing), [(1, "new")])
    at_door("CREATE SCHEMA tsql_test_other.dbo")
    at_door("CREATE TABLE tsql_test_other.dbo.u AS SELECT 5 AS own")
    check("a dbo of its own", run(changing.replace("id = 1", "own = 5")), [(5,)])
    check("and main", run(f"SELECT COUNT(*) FROM {SERVER}.tsql_test_other.main.u"), [(100,)])
finally:
    drop()
print(f"linked_server: {failures} failed" if failures else f"linked_server: ok, {len(TYPES)} types")
sys.exit(1 if failures else 0)
