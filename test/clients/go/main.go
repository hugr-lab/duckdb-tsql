// go-mssqldb: a third implementation of the protocol, without UTF8_SUPPORT. It runs the queries, parameters, prepared
// statements, transactions and a cancel.
//
//	go run . <host> <port> <user>    the password in TSQL_CLIENTS_PASSWORD
package main

import (
	"context"
	"database/sql"
	"errors"
	"fmt"
	"log"
	"net/url"
	"os"
	"strings"
	"time"

	mssql "github.com/microsoft/go-mssqldb"
)

func show(value any) string {
	if bytes, ok := value.([]byte); ok {
		value = string(bytes)
	}
	if at, ok := value.(time.Time); ok {
		value = at.UTC().Format(time.RFC3339Nano)
	}
	text := fmt.Sprintf("%T %q", value, fmt.Sprint(value))
	if runes := []rune(text); len(runes) > 80 {
		text = fmt.Sprintf("%s... of %d", string(runes[:20]), len(runes))
	}
	return text
}

func failure(err error) string {
	var server mssql.Error
	if errors.As(err, &server) {
		return fmt.Sprint("error ", server.Number)
	}
	return "error " + err.Error()
}

func printRows(rows *sql.Rows, err error) {
	if err != nil {
		fmt.Println(failure(err))
		return
	}
	defer rows.Close()
	for more := true; more; more = rows.NextResultSet() {
		types, _ := rows.ColumnTypes()
		var columns []string
		for _, column := range types {
			columns = append(columns, column.Name()+" "+column.DatabaseTypeName())
		}
		fmt.Println("columns:", strings.Join(columns, ", "))
		for rows.Next() {
			values := make([]any, len(types))
			targets := make([]any, len(types))
			for i := range values {
				targets[i] = &values[i]
			}
			if err := rows.Scan(targets...); err != nil {
				fmt.Println(failure(err))
			}
			var shown []string
			for _, value := range values {
				shown = append(shown, show(value))
			}
			fmt.Println("  " + strings.Join(shown, " | "))
		}
	}
	if err := rows.Err(); err != nil {
		fmt.Println(failure(err))
	}
}

func main() {
	address := url.URL{
		Scheme:   "sqlserver",
		User:     url.UserPassword(os.Args[3], os.Getenv("TSQL_CLIENTS_PASSWORD")),
		Host:     os.Args[1] + ":" + os.Args[2],
		RawQuery: "encrypt=true&trustservercertificate=true",
	}
	db, err := sql.Open("sqlserver", address.String())
	if err != nil {
		log.Fatal(err)
	}
	defer db.Close()
	background := context.Background()
	connection, err := db.Conn(background)
	if err != nil {
		log.Fatal(err)
	}

	text, err := os.ReadFile("../queries.sql")
	if err != nil {
		log.Fatal(err)
	}
	for _, query := range strings.Split(strings.TrimSpace(string(text)), "\n") {
		if strings.HasPrefix(query, "--") {
			continue
		}
		fmt.Println("#", query)
		if strings.HasPrefix(query, "SELE") {
			printRows(connection.QueryContext(background, query))
		} else if result, err := connection.ExecContext(background, query); err != nil {
			fmt.Println(failure(err))
		} else {
			count, _ := result.RowsAffected()
			fmt.Println("rows:", count)
		}
	}

	one := func(name, query string, values ...any) {
		var value any
		if err := connection.QueryRowContext(background, query, values...).Scan(&value); err != nil {
			fmt.Printf("%s: %s\n", name, failure(err))
			return
		}
		fmt.Printf("%s: %s\n", name, show(value))
	}
	fmt.Println("# parameters")
	one("int", "SELECT @p1", 5)
	one("bigint", "SELECT @p1", int64(1)<<62)
	one("float", "SELECT @p1", 1.25)
	one("bit", "SELECT @p1", true)
	one("nvarchar", "SELECT @p1", "Привет 🦆")
	one("nvarchar(max)", "SELECT @p1", strings.Repeat("ж", 9000))
	one("varchar", "SELECT @p1", mssql.VarChar("abc"))
	one("varbinary", "SELECT @p1", []byte{65, 66})
	one("datetimeoffset", "SELECT @p1", time.Date(2026, 12, 24, 13, 14, 15, 123456000, time.UTC))
	one("NULL", "SELECT @p1", nil)
	one("IS NULL", "SELECT 1 WHERE @p1 IS NULL", nil)
	one("by name", "SELECT @a", sql.Named("a", 7))
	one("the second", "SELECT @p2", 1, "b")
	one("not declared", "SELECT @zz", 1)

	fmt.Println("# a prepared statement")
	statement, err := connection.PrepareContext(background, "SELECT @p1 * 2")
	if err != nil {
		log.Fatal(err)
	}
	total := 0
	for i := 0; i < 100; i++ {
		var value int
		if err := statement.QueryRow(i).Scan(&value); err != nil {
			fmt.Println(failure(err))
		}
		total += value
	}
	statement.Close()
	fmt.Println("a hundred times:", total)

	fmt.Println("# transactions")
	one("nothing open", "SELECT @@TRANCOUNT")
	transaction, err := connection.BeginTx(background, nil)
	if err != nil {
		log.Fatal(err)
	}
	_, err = transaction.Exec("INSERT INTO #o VALUES (@p1)", 100)
	fmt.Println("insert:", err)
	one("open", "SELECT @@TRANCOUNT")
	fmt.Println("rollback:", transaction.Rollback())
	one("rolled back", "SELECT MAX(i) FROM #o")

	fmt.Println("# a cancel")
	for _, query := range []string{
		"CREATE TABLE #n (i int)",
		"INSERT INTO #n VALUES (0), (1), (2), (3), (4), (5), (6), (7), (8), (9)",
		"INSERT INTO #n SELECT a.i FROM #n a CROSS JOIN #n b CROSS JOIN #n c CROSS JOIN #n d",
	} {
		if _, err := connection.ExecContext(background, query); err != nil {
			log.Fatal(err)
		}
	}
	short, cancel := context.WithTimeout(background, 300*time.Millisecond)
	defer cancel()
	began := time.Now()
	var sum any
	err = connection.QueryRowContext(short, "SELECT SUM(CAST(a.i AS float) * b.i * c.i) x "+
		"FROM #n a CROSS JOIN #n b CROSS JOIN #n c WHERE a.i + b.i <> c.i").Scan(&sum)
	fmt.Println("ended by the cancel:", errors.Is(err, context.DeadlineExceeded) && time.Since(began) < 10*time.Second)
	// the driver gives up the connection it cancelled on
	var alive int
	err = db.QueryRowContext(background, "SELECT 1").Scan(&alive)
	fmt.Println("the next query:", alive, err)
}
