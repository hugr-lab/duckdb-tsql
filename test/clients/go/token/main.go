// go-mssqldb signs in by token: with one it has, and with one it gets where the door says.
//
//	go-token <host> <port> <token>
package main

import (
	"context"
	"database/sql"
	"fmt"
	"os"

	mssql "github.com/microsoft/go-mssqldb"
	"github.com/microsoft/go-mssqldb/msdsn"
)

func main() {
	host, port, token := os.Args[1], os.Args[2], os.Args[3]
	failed := false
	check := func(what string, connector *mssql.Connector, err error, want bool) {
		var user string
		if err == nil {
			db := sql.OpenDB(connector)
			defer db.Close()
			err = db.QueryRow("SELECT SUSER_SNAME()").Scan(&user)
		}
		fmt.Printf("go: %s: user %q, error %v\n", what, user, err)
		if (err == nil) != want || (want && user != "toy|of the token") {
			failed = true
		}
	}
	config, err := msdsn.Parse(fmt.Sprintf("sqlserver://%s:%s?TrustServerCertificate=true", host, port))
	if err != nil {
		panic(err)
	}
	for _, try := range []struct {
		token string
		want  bool
	}{{token, true}, {"another", false}} {
		has, err := mssql.NewSecurityTokenConnector(config, func(context.Context) (string, error) { return try.token, nil })
		check("has a token", has, err, try.want)
		gets, err := mssql.NewActiveDirectoryTokenConnector(config, mssql.FedAuthADALWorkflowMSI,
			func(_ context.Context, resource, authority string) (string, error) {
				if resource != "api://door" || authority != "https://login.example/tenant" {
					return "", fmt.Errorf("asked for %s at %s", resource, authority)
				}
				return try.token, nil
			})
		check("gets a token", gets, err, try.want)
	}
	if failed {
		os.Exit(1)
	}
}
