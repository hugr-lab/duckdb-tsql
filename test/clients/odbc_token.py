"""Microsoft's ODBC driver, by mssql-python, signs in with a token it was given: odbc_token.py <host> <port> <token>"""

import struct
import sys

import mssql_python

ACCESS_TOKEN = 1256  # SQL_COPT_SS_ACCESS_TOKEN

host, port, token = sys.argv[1:4]
failed = False
for value, want in ((token, True), ("another", False)):
    encoded = value.encode("utf-16-le")
    user = error = None
    try:
        connection = mssql_python.connect(
            f"SERVER={host},{port};TrustServerCertificate=yes;",
            attrs_before={ACCESS_TOKEN: struct.pack("<I", len(encoded)) + encoded},
        )
        cursor = connection.cursor()
        cursor.execute("SELECT SUSER_SNAME()")
        user = cursor.fetchone()[0]
        connection.close()
    except mssql_python.Error as ex:
        error = type(ex).__name__
    print(f"odbc: has a token: user {user}, error {error}")
    failed |= (user == "toy|of the token") != want
sys.exit(failed)
