# Settings

All are global, and a door reads them **when it starts**: set them before `tsql_serve`.

| Setting | Default | What |
| --- | --- | --- |
| `tsql_max_connections` | `1000` | clients a door serves at once |
| `tsql_max_logins` | `100` | clients that may sign in at once; the next ones wait for a place |
| `tsql_max_logins_per_address` | `0` | clients of one address that may sign in at once, `0` for no limit. Leave it off when a linked server or a proxy opens many connections from one address |
| `tsql_login_timeout` | `15` | seconds a client has to sign in |
| `tsql_login_grace` | `2` | seconds after which a client that has not signed in makes room for another one, when all places are taken; `0` for never |
| `tsql_token_timeout` | `300` | seconds a client has to get a token, when it signs in by one and has none |
| `tsql_max_token_waits` | `0` | clients that may get a token at once, `0` for half of `tsql_max_connections` |
| `tsql_certificate_refresh` | `60` | seconds after which a door looks for a [renewed certificate](../serving.md#a-renewed-certificate); 0 for never |
| `tsql_max_request_size` | `'64MB'` | the largest request a client may send |
| `tsql_answer_piece_size` | `'1MB'` | rows of an answer are encoded and sent in pieces of about this size |
| `tsql_send_buffer_size` | `'64KB'` | packets are encrypted and sent in blocks of this size |

```sql
SET GLOBAL tsql_max_connections = 200;
SET GLOBAL tsql_max_request_size = '256MB';
CALL tsql_serve(...);
```

DuckDB's own settings that matter for a door: `memory_limit`, which holds for the door's memory too, and `threads`.
