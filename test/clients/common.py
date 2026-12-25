"""What the Python clients share: where the server is, the queries, and how an answer is printed."""

import os
import sys


def server():
    """Host, port, user and password: `<client>.py <host> <port> <user>`, the password in TSQL_CLIENTS_PASSWORD."""
    host, port, user = sys.argv[1:4]
    return host, port, user, os.environ["TSQL_CLIENTS_PASSWORD"]


def queries():
    path = os.path.join(os.path.dirname(os.path.abspath(__file__)), "queries.sql")
    with open(path, encoding="utf-8") as file:
        return [line.strip() for line in file if line.strip() and not line.startswith("--")]


def show(value):
    text = str(value)
    if len(text) > 80:
        text = f"{text[:20]}... of {len(text)}"
    return f"{type(value).__name__} {text}"


def print_results(cursor):
    while True:
        if cursor.description:
            print("columns:", ", ".join(column[0] for column in cursor.description))
            for row in cursor.fetchall():
                print("  " + " | ".join(show(value) for value in row))
        else:
            print("rows:", cursor.rowcount)
        if not cursor.nextset():
            return


def step(name, run, error):
    """Prints what `run` returns, or what `error` makes of its exception."""
    try:
        result = run()
        print(f"{name}: " + (", ".join(show(value) for value in result) if isinstance(result, tuple) else show(result)))
    except Exception as ex:  # the clients' exceptions have no common class
        print(f"{name}: error {error(ex)}")
