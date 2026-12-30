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
    ("TSQL_VARCHAR(12)", "'привет'", "привет"),
    ("TSQL_VARCHAR(5)", "'привет'", "пр"),
    ("TSQL_VARCHAR(8000)", "repeat('ж', 5000)", "ж" * 4000),
    ("TSQL_NVARCHAR(5)", "'привет'", "приве"),
    ("TSQL_NVARCHAR(4000)", "repeat('ж', 5000)", "ж" * 4000),
    # a column is never char or binary: these come from CREATE TABLE AS over a cast
    ("TSQL_CHAR(4)", "'ж'", "ж  "),
    ("TSQL_NCHAR(4)", "'ж'", "ж   "),
    ("TSQL_BINARY(4)", "258::INTEGER", b"\x00\x00\x01\x02"),
    ("TSQL_VARBINARY(3)", "258::INTEGER", b"\x00\x01\x02"),
    ("TSQL_VARBINARY('max')", "258::INTEGER", b"\x00\x00\x01\x02"),
    ("INTEGER[]", "[1, 2]", "[1, 2]"),
    # not {'a': 1}: MSOLEDBSQL takes braces in EXEC ... AT for its own escapes
    ("STRUCT(a INTEGER)", "struct_pack(a := 1)", "{'a': 1}"),
    ("ENUM('a', 'b')", "'a'", "a"),
    ("INTERVAL", "INTERVAL 1 DAY", "1 day"),
]
# expressions of texts: what the provider takes depends on max and on varchar or nvarchar, so each must have its own type
EXPRESSIONS = [
    ("'q'", "q"),
    ("N'ж'", "ж"),
    ("0x0102", b"\x01\x02"),
    ("CASE WHEN id > 0 THEN 'many' ELSE 'x' END", "many"),
    ("CASE WHEN id > 0 THEN name ELSE N'x' END", "имя"),
    ("CASE WHEN id > 0 THEN code ELSE N'x' END", "код"),
    ("CASE WHEN id > 0 THEN code ELSE name END", "код"),
    ("CASE WHEN id > 0 THEN id ELSE '5' END", 1),
    ("COALESCE(name, N'none')", "имя"),
    ("COALESCE(CAST(name AS varchar(9)), 'none')", "имя"),
    ("UPPER(CAST(name AS varchar(20)))", "ИМЯ"),
    ("UPPER(CAST(name AS nvarchar(max)))", "ИМЯ"),
    ("REVERSE(CAST(name AS varchar(max)))", "ями"),
    ("SPACE(id)", " "),
    ("name + N'x'", "имяx"),
    ("name + 'x'", "имяx"),
    ("code + N'x'", "кодx"),
    ("CAST(id AS varchar(12)) + '-' + code", "1-код"),
    ("CAST(name AS nvarchar(max)) + code", "имякод"),
    ("CAST(name AS nchar(5))", "имя  "),
    ("CAST(id AS char(3))", "1  "),
    ("CAST(id AS varbinary(8))", b"\x00\x00\x00\x01"),
    ("CAST(id AS binary(5))", b"\x00\x00\x00\x00\x01"),
    ("CAST(id AS varbinary(4)) + 0x05", b"\x00\x00\x00\x01\x05"),
    ("CAST(name AS nvarchar(max))", "имя"),
    ("MAX(CAST(name AS nvarchar(max)))", "имя"),
    ("MAX(UPPER(CAST(name AS varchar(20))))", "ИМЯ"),
]
UNIONS = [
    ("'a'", "'bcd'", ["a", "bcd"]),
    ("CAST(name AS nvarchar(20))", "N'x'", ["x", "имя"]),
    ("name", "N'x'", ["x", "имя"]),
    ("name", "CAST(name AS nvarchar(max)) + N'x'", ["имя", "имяx"]),
    ("code", "'x'", ["x", "код"]),
]
# with SQL Server's answers over 1, 2, 2 and NULL
AGGREGATES = [
    ("COUNT(*)", 4),
    ("COUNT_BIG(n)", 3),
    ("SUM(n)", 5),
    ("AVG(n)", 1),
    ("SUM(CAST(n AS bigint))", 5),
    ("AVG(CAST(n AS decimal(9, 2)))", Decimal("1.666666")),
    ("SUM(DISTINCT n)", 3),
    ("VARP(n) * 9", 2.0),
    ("CHECKSUM_AGG(n)", 1),
]
# of EXEC ('... ? ...', @x) AT
PARAMETERS = [
    ("bit", "1"),
    ("tinyint", "255"),
    ("smallint", "-5"),
    ("int", "7"),
    ("bigint", "9223372036854775807"),
    ("decimal(18, 4)", "12.3456"),
    ("decimal(38, 10)", "-1.5"),
    ("money", "1.25"),
    ("real", "1.5"),
    ("float", "2.5"),
    ("date", "'2026-12-25'"),
    ("time(3)", "'10:11:12.123'"),
    ("datetime", "'2026-12-25 10:11:12'"),
    ("datetime2(3)", "'2026-12-25 10:11:12.123'"),
    ("datetimeoffset(3)", "'2026-12-25 10:11:12.123 +00:00'"),
    ("uniqueidentifier", "'6F9619FF-8B86-D011-B42D-00C04FC964FF'"),
    ("varbinary(5)", "0x0102"),
    ("varchar(20)", "'text'"),
    ("nvarchar(20)", "N'привет'"),
    ("nvarchar(max)", "REPLICATE(CAST(N'я' AS nvarchar(max)), 9000)"),
    ("int", "NULL"),
]
PUSHED = (
    f"SELECT a.kind, COUNT(*) c FROM {SERVER}.tsql_test.main.t a "
    f"JOIN {SERVER}.tsql_test_other.main.u b ON a.id = b.id GROUP BY a.kind"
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
    "@provstr = 'Encrypt=yes;TrustServerCertificate=yes'",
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

    check("a table", run(f"SELECT id, kind FROM {SERVER}.tsql_test.main.t WHERE id = 3"), [(3, "k1")])
    check("a view", run(f"SELECT COUNT(*) FROM {SERVER}.tsql_test.main.v"), [(10,)])
    check("text", run(f"SELECT COUNT(*) FROM {SERVER}.tsql_test.main.t WHERE kind = 'k1'"), [(500,)])
    # beyond one packet: SQL Server 2022 hung up on two packets in one TLS record
    at_door(
        "CREATE TABLE tsql_test.many AS SELECT range::BIGINT AS id, range::DECIMAL(18,2) AS amount FROM range(50000)"
    )
    many = run(f"SELECT id, amount FROM {SERVER}.tsql_test.main.many")
    check("many rows", (len(many), sum(row[0] for row in many)), (50000, 1249975000))
    check("two databases", sorted(run(PUSHED)), [("k0", 50), ("k1", 50)])
    run("SET SHOWPLAN_ALL ON")
    plan = [row[0] for row in run(PUSHED) if "Remote Query" in row[0]]
    run("SET SHOWPLAN_ALL OFF")
    check(
        "one text for the join and the aggregate",
        (len(plan), "GROUP BY" in plan[0] and "tsql_test_other" in plan[0]),
        (1, True),
    )
    fails(f"SELECT * FROM {SERVER}.tsql_test.main.nosuch", 7314)

    for number, (kind, value, expected) in enumerate(TYPES):
        try:
            at_door(
                f"CREATE TABLE tsql_test.k{number} AS SELECT 1 AS n, ({value})::{kind} AS x UNION ALL SELECT 2, NULL"
            )
            rows = run(f"SELECT x FROM {SERVER}.tsql_test.main.k{number} ORDER BY n")
            got = rows[0][0]
            check(kind, str(got) if isinstance(expected, str) else got, expected)
            check(kind + ", NULL", rows[1][0], None)
        except pymssql.Error as ex:
            check(kind, ex.args, expected)

    at_door("CREATE TABLE tsql_test.e AS SELECT 1::INTEGER AS id, 'имя' AS name, 'код'::TSQL_VARCHAR(10) AS code")
    for expression, expected in EXPRESSIONS:
        try:
            check(expression, run(f"SELECT {expression} AS x FROM {SERVER}.tsql_test.main.e"), [(expected,)])
        except pymssql.Error as ex:
            check(expression, ex.args, expected)
    version = run("SELECT CAST(SERVERPROPERTY('ProductMajorVersion') AS int)")[0][0]
    for first, second, expected in UNIONS:
        source = f"FROM {SERVER}.tsql_test.main.e"
        try:
            if version in (15, 16) and (first, second) == ("code", "'x'"):
                expected = ["???", "x"]  # what SQL Server 2019 and 2022 make of the N'x' they send; 2025 does not
            got = run(f"SELECT {first} AS x {source} UNION ALL SELECT {second} {source}")
            check(f"{first} UNION ALL {second}", sorted(row[0] for row in got), expected)
        except pymssql.Error as ex:
            check(f"{first} UNION ALL {second}", ex.args, expected)
    at_door("CREATE TABLE tsql_test.a AS SELECT * FROM (VALUES (1::INTEGER), (2), (2), (NULL)) v(n)")
    for expression, expected in AGGREGATES:
        try:
            got = run(f"SELECT {expression} AS x FROM {SERVER}.tsql_test.main.a")[0][0]
            check(expression, round(got, 6), expected)
        except pymssql.Error as ex:
            check(expression, ex.args, expected)
    # SQL Server asks for the rows in its own order and trusts it: with another one it loses rows without an error
    at_door("CREATE TABLE tsql_test.m AS SELECT uuid() AS g, 'ключ ' || range AS s FROM range(5000)")
    run("CREATE TABLE #m (g uniqueidentifier, s varchar(40) COLLATE Latin1_General_100_BIN2_UTF8)")
    run(f"INSERT INTO #m SELECT g, s FROM {SERVER}.tsql_test.main.m")
    for column in ("g", "s"):
        joined = (
            f"SELECT COUNT(*) FROM #m l JOIN {SERVER}.tsql_test.main.m r ON l.{column} = r.{column} OPTION (MERGE JOIN)"
        )
        check(f"a merge join on {column}", run(joined), [(5000,)])
    at_door("CREATE VIEW tsql_test.fixed AS SELECT name::TSQL_NCHAR(5) AS name FROM tsql_test.e")
    check("a view over a cast to nchar", run(f"SELECT name FROM {SERVER}.tsql_test.main.fixed"), [("имя  ",)])
    at_door("CREATE MACRO tsql_test.lower(x) AS 'broken'")
    check("a macro named as a function", run(f"SELECT COUNT(*) FROM {SERVER}.tsql_test.main.v WHERE id < 3"), [(3,)])

    # a nested schema is one name with dots; its namesake in another schema has other columns
    for schema in ("a", "a.b", "c", "c.b"):
        at_door(f"CREATE SCHEMA tsql_test.{schema}")
    at_door("CREATE TABLE tsql_test.a.b.t AS SELECT 1::INTEGER AS id, 'a.b' AS place")
    at_door("CREATE TABLE tsql_test.c.b.t AS SELECT 'c.b' AS other")
    nested = f"SELECT * FROM {SERVER}.tsql_test.[a.b].t"
    check("a nested schema", run(nested + " WHERE id = 1"), [(1, "a.b")])
    check("its namesake", run(f"SELECT * FROM {SERVER}.tsql_test.[c.b].t"), [("c.b",)])
    joined = f"SELECT COUNT(*) FROM {SERVER}.tsql_test.[a.b].t x JOIN {SERVER}.tsql_test.main.t y ON x.id = y.id"
    check("a join with it", run(joined), [(1,)])
    fails(f"SELECT * FROM {SERVER}.tsql_test.b.t", 7314)

    # the provider asks @@max_precision before it sends a decimal
    for kind, value in PARAMETERS:
        sent = f"DECLARE @x {kind} = {value}; EXEC ('SELECT ? AS x', @x) AT {SERVER}"
        try:
            check(f"a parameter {kind}", run(sent), run(f"DECLARE @x {kind} = {value}; SELECT @x AS x"))
        except pymssql.Error as ex:
            check(f"a parameter {kind}", ex.args, value)

    # a request of many packets: the driver has to be able to encrypt the size the door chose
    for length in (8150, 1000000):
        value = f"DECLARE @j nvarchar(max) = REPLICATE(CONVERT(nvarchar(max), N'ж'), {length}) + N'x'; "
        check(f"a parameter of {length}", run(value + f"EXEC ('SELECT LEN(?) AS n', @j) AT {SERVER}"), [(length + 1,)])

    # what SSMS builds its tree from, and the procedures beside it
    check("databases", {row[0] for row in run(f"EXEC sp_catalogs {SERVER}")} >= {"tsql_test", "tsql_test_other"}, True)
    tables = run(f"EXEC sp_tables_ex {SERVER}, @table_catalog = 'tsql_test'")
    seen = {(row[1], row[2], row[3]) for row in tables}
    wanted = {("main", "t", "TABLE"), ("main", "v", "VIEW"), ("a.b", "t", "TABLE"), ("c.b", "t", "TABLE")}
    check("tables and views", (wanted - seen, {kind for _, _, kind in seen}), (set(), {"TABLE", "VIEW"}))
    columns = run(f"EXEC sp_columns_ex {SERVER}, 't', 'a.b', 'tsql_test'")
    check("columns", [(row[1], row[3], row[5]) for row in columns], [("a.b", "id", "int"), ("a.b", "place", "varchar")])
    every = run(f"EXEC sp_columns_ex {SERVER}, @table_catalog = 'tsql_test', @table_schema = 'main'")
    check("columns of every type", len([row for row in every if row[2].startswith("k") and row[3] == "x"]), len(TYPES))

    # a set of rows goes to EXEC AT as JSON: docs/design.md
    at_door("CREATE TABLE tsql_test.target (id INTEGER, name VARCHAR, amount DECIMAL(18, 4))")
    rows = """DECLARE @rows TABLE (id int, name nvarchar(50), amount decimal(18, 4))
        INSERT @rows VALUES (1, N'один', 1.5), (2, N'two', NULL)
        DECLARE @j nvarchar(max) = (SELECT id, name, amount FROM @rows FOR JSON PATH, INCLUDE_NULL_VALUES)
        EXEC ('QUACK INSERT INTO tsql_test.target FROM (SELECT unnest(from_json(?::JSON,
            ''[{"id":"INTEGER","name":"VARCHAR","amount":"DECIMAL(18,4)"}]''), recursive := true))', @j) AT """
    run(rows + SERVER)
    got = run(f"SELECT id, name, amount FROM {SERVER}.tsql_test.main.target ORDER BY id")
    check("rows as JSON", got, [(1, "один", Decimal("1.5000")), (2, "two", None)])

    # the compiled plan of the same text is no longer right, and SQL Server compiles it again
    changing = f"EXEC sp_executesql N'SELECT * FROM {SERVER}.tsql_test_other.main.u WHERE id = 1'"
    check("before a change", run(changing), [(1,)])
    at_door("ALTER TABLE tsql_test_other.u ADD COLUMN more VARCHAR DEFAULT 'new'")
    check("after it", run(changing), [(1, "new")])
    own = f"SELECT * FROM {SERVER}.tsql_test_other.dbo.u"
    fails(own, 7314)
    at_door("CREATE SCHEMA tsql_test_other.dbo")
    at_door("CREATE TABLE tsql_test_other.dbo.u AS SELECT 5 AS own")
    check("a schema dbo", run(own), [(5,)])
    check("beside main", run(f"SELECT COUNT(*) FROM {SERVER}.tsql_test_other.main.u"), [(100,)])
finally:
    drop()
print(f"linked_server: {failures} failed" if failures else f"linked_server: ok, {len(TYPES)} types")
sys.exit(1 if failures else 0)
