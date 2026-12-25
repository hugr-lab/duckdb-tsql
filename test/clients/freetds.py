"""FreeTDS, by pymssql: another implementation of the protocol, which writes parameters into the text."""

import datetime
import decimal

import pymssql

from common import print_results, queries, server, step


def error(ex):
    number = ex.args[0] if ex.args else ex
    # some come as (number, text), some as one pair
    return number[0] if isinstance(number, tuple) else number


def connect(**options):
    host, port, user, password = server()
    return pymssql.connect(
        server=host, port=port, user=user, password=password, encryption="require", tds_version="7.4", **options
    )


connection = connect(autocommit=True)
for query in queries():
    print("#", query)
    try:
        cursor = connection.cursor()
        cursor.execute(query)
        print_results(cursor)
    except pymssql.Error as ex:
        print("error", error(ex))


def one(query, *values):
    cursor = connection.cursor()
    cursor.execute(query, values)
    return tuple(cursor.fetchone())


print("# parameters")
for value in (5, 1.25, "it's Привет", decimal.Decimal("1.50"), None, datetime.date(2026, 12, 24)):
    step(type(value).__name__, lambda value=value: one("SELECT %s AS x", value), error)

print("# transactions")
manual = connect()
cursor = manual.cursor()
cursor.execute("CREATE TABLE #m (x int)")
manual.commit()
cursor.executemany("INSERT INTO #m VALUES (%d)", [(1,), (2,)])


def rows():
    cursor.execute("SELECT count(x) + 0 AS n, @@TRANCOUNT AS t FROM #m")
    return tuple(cursor.fetchone())


step("open", rows, error)
manual.rollback()
step("after a rollback", rows, error)
