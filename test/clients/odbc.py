"""Microsoft's ODBC driver, by mssql-python: the queries, parameters of every type, transactions."""

import datetime
import decimal
import uuid

import mssql_python

from common import print_results, queries, server, step


def error(ex):
    # the driver's class says which kind; the server's text is DuckDB's own
    return type(ex).__name__


def connect(autocommit, extra=""):
    host, port, user, password = server()
    return mssql_python.connect(
        f"SERVER={host},{port};UID={user};PWD={password};TrustServerCertificate=yes;{extra}", autocommit=autocommit
    )


connection = connect(True)
for query in queries():
    print("#", query)
    try:
        cursor = connection.cursor()
        cursor.execute(query)
        print_results(cursor)
    except mssql_python.Error as ex:
        print("error", error(ex))


def one(query, *values):
    cursor = connection.cursor()
    cursor.execute(query, *values)
    return tuple(cursor.fetchone())


def count(query, *values):
    return connection.cursor().execute(query, *values).rowcount


print("# parameters")
for name, value in {
    "int": 5,
    "bigint": 1 << 60,
    "float": 1.25,
    "bit": True,
    "nvarchar": "Привет 🦆",
    "varchar": "abc",
    "nvarchar(max)": "ж" * 9000,
    "varbinary": b"\0\1",
    "decimal": decimal.Decimal("-12.340"),
    "date": datetime.date(2026, 12, 24),
    "datetime2": datetime.datetime(2026, 12, 24, 1, 2, 3, 456000),
    "time": datetime.time(1, 2, 3),
    "uniqueidentifier": uuid.UUID("6f9619ff-8b86-d011-b42d-00c04fc964ff"),
}.items():
    step(name, lambda value=value: one("SELECT ? AS x", value), error)

count("CREATE TABLE #p (id int, s nvarchar(20), d decimal(10,2), t datetime2)")
insert = "INSERT INTO #p VALUES (?, ?, ?, ?)"
step("insert", lambda: count(insert, 1, "ж", decimal.Decimal("1.5"), datetime.datetime(2026, 1, 1)), error)
step("insert NULLs", lambda: count(insert, 2, None, None, None), error)


def insert_many():
    connection.cursor().executemany(insert, [(i, f"s{i}", decimal.Decimal(i), None) for i in range(10, 110)])
    return one("SELECT count(id), min(s) FROM #p WHERE id >= ?", 10)


def repeat():
    cursor = connection.cursor()
    total = 0
    for i in range(10, 60):
        cursor.execute("SELECT id FROM #p WHERE s = ?", f"s{i}")
        total += cursor.fetchone()[0]
    return total


step("executemany", insert_many, error)
step("one statement again and again", repeat, error)
step("= NULL", lambda: one("SELECT count(id) FROM #p WHERE s = ?", None), error)
step("TOP", lambda: one("SELECT TOP (?) id FROM #p ORDER BY id", 1), error)
step("OFFSET", lambda: one("SELECT id FROM #p ORDER BY id OFFSET ? ROWS FETCH NEXT ? ROWS ONLY", 1, 1), error)
step("LIKE", lambda: one("SELECT count(id) FROM #p WHERE s LIKE ?", "s1%"), error)
step("IN", lambda: one("SELECT count(id) FROM #p WHERE id IN (?, ?, ?)", 1, 2, 3), error)
step("UPDATE", lambda: count("UPDATE #p SET s = ?, d = ? WHERE id = ?", "new", decimal.Decimal("3.1"), 1), error)
step("DELETE", lambda: count("DELETE FROM #p WHERE id > ?", 100), error)
step("a table that is not there", lambda: one("SELECT * FROM nosuch WHERE a = ?", 1), error)
step("after the error", lambda: one("SELECT ? AS x", 1), error)

print("# transactions")
manual = connect(False)
manual.cursor().execute("CREATE TABLE #m (x int)")
manual.commit()


def rows():
    return tuple(manual.cursor().execute("SELECT count(x) + 0 AS n, @@TRANCOUNT AS t FROM #m").fetchone())


manual.cursor().execute("INSERT INTO #m VALUES (1)")
step("open", rows, error)
manual.rollback()
step("after a rollback", rows, error)
manual.cursor().execute("INSERT INTO #m VALUES (1), (2)")
manual.commit()
step("after a commit", rows, error)
manual.rollback()

print("# a pooled connection starts anew")
sessions = set()
for _ in range(2):
    pooled = connect(True)
    sessions.add(pooled.cursor().execute("SELECT @@SPID AS s").fetchone()[0])
    # fails if the table of the round before is still there
    step("create", lambda: pooled.cursor().execute("CREATE TABLE #pooled (x int)").rowcount, error)
    pooled.close()
print("the same session:", len(sessions) == 1)
