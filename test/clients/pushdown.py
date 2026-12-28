"""The texts a linked server pushes (pushdown.sql, written by linked_pushdown.py), over tables that are the same on both
sides: SQL Server's from T-SQL, the door's from DuckDB's SQL. An answer is printed sorted, a long one as a hash."""

import hashlib
import os

import pymssql

from common import server

DATABASE = "tsql_pushdown"
ROWS = 20000
SHOWN = 8
# in the T-SQL of SQL Server 2019, which has no GENERATE_SERIES
TSQL_TABLES = [
    """CREATE TABLE t1 (id int NOT NULL PRIMARY KEY, name nvarchar(50), code varchar(10), amount decimal(18, 4),
    created datetime2(3), dt datetime, flag bit, uid uniqueidentifier, data varbinary(16), f float, d date, big bigint,
    tm time, ti tinyint, mo decimal(19, 4), dto datetimeoffset)""",
    f"""INSERT INTO t1 SELECT value, CONCAT(N'row ', value), CONCAT('C', value % 50), value * 1.5,
    DATEADD(day, value % 900, '2024-01-01'), DATEADD(hour, value, '2024-01-01'), value % 2,
    CAST(STUFF(STUFF(STUFF(STUFF(h, 21, 0, '-'), 17, 0, '-'), 13, 0, '-'), 9, 0, '-') AS uniqueidentifier),
    CAST(value AS varbinary(4)), value / 4e0, DATEADD(day, value % 900, '2024-01-01'),
    CAST(value AS bigint) * 1000000000, '01:02:03', value % 200, value,
    DATEADD(second, value, CAST('2026-01-01 00:00:00 +00:00' AS datetimeoffset))
    FROM (SELECT TOP {ROWS} CAST(ROW_NUMBER() OVER (ORDER BY (SELECT NULL)) AS int) AS value
    FROM sys.all_columns a CROSS JOIN sys.all_columns b) n CROSS APPLY
    (SELECT CONVERT(varchar(32), HASHBYTES('MD5', CAST(value AS varchar(10))), 2) AS h) x""",
    "CREATE TABLE t2 (id int NOT NULL PRIMARY KEY, t1_id int NOT NULL, qty int NOT NULL, note varchar(20))",
    "INSERT INTO t2 SELECT id, id % 5000 + 1, id % 7, code FROM t1",
    # stays at SQL Server, to be joined with the door's
    "CREATE TABLE loc (id int NOT NULL PRIMARY KEY, label nvarchar(20))",
    "INSERT INTO loc VALUES (1, N'one'), (2, N'two'), (3, N'three')",
]
DUCKDB_TABLES = [
    f"ATTACH OR REPLACE ':memory:' AS {DATABASE}",
    f"""CREATE TABLE {DATABASE}.t1 (id INTEGER PRIMARY KEY, name VARCHAR, code VARCHAR, amount DECIMAL(18, 4),
    created TIMESTAMP_MS, dt TIMESTAMP_MS, flag BOOLEAN, uid UUID, data BLOB, f DOUBLE, d DATE, big BIGINT,
    tm TIME, ti UTINYINT, mo DECIMAL(19, 4), dto TIMESTAMPTZ)""",
    f"""INSERT INTO {DATABASE}.t1 SELECT i, 'row ' || i, 'C' || i % 50, i * 1.5,
    '2024-01-01'::DATE + (i % 900)::INTEGER, '2024-01-01'::TIMESTAMP + to_hours(i), i % 2 = 1, md5(i::VARCHAR)::UUID,
    from_hex(printf('%08X', i)), i / 4, '2024-01-01'::DATE + (i % 900)::INTEGER, i * 1000000000, '01:02:03',
    i % 200, i, '2026-01-01 00:00:00+00'::TIMESTAMPTZ + to_seconds(i) FROM range(1, {ROWS} + 1) r(i)""",
    f"""CREATE TABLE {DATABASE}.t2 (id INTEGER PRIMARY KEY, t1_id INTEGER NOT NULL, qty INTEGER NOT NULL,
    note VARCHAR)""",
    f"INSERT INTO {DATABASE}.t2 SELECT id, id % 5000 + 1, id % 7, code FROM {DATABASE}.t1",
]


def connect():
    host, port, user, password = server()
    # one a request runs away with must not hold CI
    return pymssql.connect(server=host, port=port, user=user, password=password, autocommit=True, timeout=60)


def make_tsql_tables(cursor):
    cursor.execute(f"DROP DATABASE IF EXISTS {DATABASE}")
    cursor.execute(f"CREATE DATABASE {DATABASE} COLLATE Latin1_General_100_BIN2_UTF8")
    cursor.execute(f"USE {DATABASE}")
    for table in TSQL_TABLES:
        cursor.execute(table)


def drop_tsql_tables(cursor):
    cursor.execute("USE master")
    cursor.execute(f"DROP DATABASE IF EXISTS {DATABASE}")


def read(name):
    path = os.path.join(os.path.dirname(os.path.abspath(__file__)), name)
    with open(path, encoding="utf-8") as file:
        return [line.strip() for line in file if line.strip() and not line.startswith("--")]


def text(value):
    if isinstance(value, float):
        return f"{value:.9g}"  # sums of floats differ in the last digits, by the order of the rows
    if isinstance(value, bytes):
        return value.hex()
    return str(value)


def answer(cursor, sql):
    """The types of the columns, by the values that are not NULL, and the rows as sorted texts."""
    cursor.execute(sql)
    rows = cursor.fetchall()
    types = [
        "/".join(sorted({type(row[i]).__name__ for row in rows if row[i] is not None})) or "NULL"
        for i in range(len(cursor.description))
    ]
    return types, sorted(" | ".join(text(value) for value in row) for row in rows)


def main():
    cursor = connect().cursor()
    try:
        cursor.execute("QUACK SELECT 1")
        cursor.fetchall()
        is_door = True
    except pymssql.Error:
        is_door = False
    if is_door:
        for table in DUCKDB_TABLES:
            cursor.execute("QUACK " + table)
    else:
        make_tsql_tables(cursor)
    for sql in read("pushdown.sql"):
        print("--", sql)
        try:
            types, rows = answer(cursor, sql)
        except pymssql.Error as ex:
            print("error", ex.args[0])
            cursor = connect().cursor()
            continue
        print(f"{len(rows)} rows of {', '.join(types)}")
        if len(rows) > SHOWN:
            print(" ", hashlib.sha256("\n".join(rows).encode()).hexdigest()[:16], "from", rows[0])
        else:
            for row in rows:
                print(" ", row)
    if not is_door:
        drop_tsql_tables(cursor)


if __name__ == "__main__":
    main()
