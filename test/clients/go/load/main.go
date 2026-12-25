// Many connections at once: all are open together, then each runs its own queries and checks every answer against what
// it alone asked for. Ends with an error when one is wrong or fails.
//
//	go run ./load <host> <port> <user> <connections> <rounds>    the password in TSQL_CLIENTS_PASSWORD
package main

import (
	"context"
	"database/sql"
	"fmt"
	"log"
	"net/url"
	"os"
	"sort"
	"strconv"
	"sync"
	"time"

	_ "github.com/microsoft/go-mssqldb"
)

// One round of one connection: a parameter, its temporary table, a transaction, some rows
func round(connection *sql.Conn, id, number int) error {
	background := context.Background()
	mine := id*1000000 + number
	var got, count int
	if err := connection.QueryRowContext(background, "SELECT @p1 + 1", mine).Scan(&got); err != nil {
		return err
	}
	if got != mine+1 {
		return fmt.Errorf("asked for %d, got %d", mine+1, got)
	}
	transaction, err := connection.BeginTx(background, nil)
	if err != nil {
		return err
	}
	if _, err := transaction.Exec("INSERT INTO #mine VALUES (@p1)", mine); err != nil {
		return err
	}
	if number%2 == 1 {
		err = transaction.Rollback()
	} else {
		err = transaction.Commit()
	}
	if err != nil {
		return err
	}
	if err := connection.QueryRowContext(background, "SELECT COUNT(x), MAX(x) FROM #mine").Scan(&count, &got); err != nil {
		return err
	}
	if committed := number/2 + 1; count != committed || got != mine-number%2 {
		return fmt.Errorf("its table has %d rows up to %d, not %d up to %d", count, got, committed, mine-number%2)
	}
	rows, err := connection.QueryContext(background, "SELECT a.x + b.x * 32 + @p1 AS n FROM #many a CROSS JOIN #many b", mine)
	if err != nil {
		return err
	}
	defer rows.Close()
	sum := 0
	for count = 0; rows.Next(); count++ {
		if err := rows.Scan(&got); err != nil {
			return err
		}
		sum += got - mine
	}
	if count != 1024 || sum != 1023*1024/2 {
		return fmt.Errorf("%d rows with the sum %d", count, sum)
	}
	return rows.Err()
}

func main() {
	connections, err := strconv.Atoi(os.Args[4])
	if err != nil {
		log.Fatal(err)
	}
	rounds, err := strconv.Atoi(os.Args[5])
	if err != nil {
		log.Fatal(err)
	}
	address := url.URL{
		Scheme:   "sqlserver",
		User:     url.UserPassword(os.Args[3], os.Getenv("TSQL_CLIENTS_PASSWORD")),
		Host:     os.Args[1] + ":" + os.Args[2],
		RawQuery: "encrypt=true&trustservercertificate=true&dial+timeout=60&connection+timeout=120",
	}
	db, err := sql.Open("sqlserver", address.String())
	if err != nil {
		log.Fatal(err)
	}
	defer db.Close()

	var opened, ended sync.WaitGroup
	var lock sync.Mutex
	var times []time.Duration
	failures := 0
	fail := func(id int, err error) {
		lock.Lock()
		defer lock.Unlock()
		if failures++; failures <= 10 {
			fmt.Printf("connection %d: %v\n", id, err)
		}
	}
	start := make(chan struct{})
	began := time.Now()
	for id := 0; id < connections; id++ {
		opened.Add(1)
		ended.Add(1)
		go func() {
			defer ended.Done()
			connection, err := db.Conn(context.Background())
			for _, query := range []string{
				"CREATE TABLE #mine (x int)",
				"CREATE TABLE #many (x int)",
				"INSERT INTO #many VALUES (0), (1), (2), (3), (4), (5), (6), (7), (8), (9), (10), (11), (12), (13), (14), (15)",
				"INSERT INTO #many SELECT x + 16 FROM #many",
			} {
				if err == nil {
					_, err = connection.ExecContext(context.Background(), query)
				}
			}
			opened.Done()
			if err != nil {
				fail(id, err)
				return
			}
			defer connection.Close()
			<-start
			for number := 0; number < rounds; number++ {
				at := time.Now()
				if err := round(connection, id, number); err != nil {
					fail(id, err)
					return
				}
				lock.Lock()
				times = append(times, time.Since(at))
				lock.Unlock()
			}
		}()
	}
	opened.Wait()
	open := time.Since(began)
	began = time.Now()
	close(start)
	ended.Wait()
	took := time.Since(began)
	if failures > 0 {
		log.Fatalf("%d of %d connections failed", failures, connections)
	}
	sort.Slice(times, func(i, j int) bool { return times[i] < times[j] })
	fmt.Printf("%d connections open in %.1f s; %d rounds in %.1f s, %.0f a second; the median %d ms, 99%% within %d ms\n",
		connections, open.Seconds(), len(times), took.Seconds(), float64(len(times))/took.Seconds(),
		times[len(times)/2].Milliseconds(), times[len(times)*99/100].Milliseconds())
}
