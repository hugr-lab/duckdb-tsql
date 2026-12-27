# Spec 014: a door takes a renewed certificate

- **Status**: implemented
- **Date**: 2026-12-27
- **Author**: hugr lab

## Summary

A door changes its certificate while it serves: new connections get the new one, open ones go on. On its own it follows the files it was started with, or
a secret. With a platform that follows certificates for all its doors, such as duckdb-acl, it takes the pair from there: version 7 of the contract.

## Problem

- `tsql_serve` reads `cert` and `key` once. A renewed certificate needs `tsql_stop` and `tsql_serve`, which cuts every client off and rolls their
  transactions back. After `SET enable_external_access = false`, which the documentation advises, the door cannot be started again at all.
- **Certificates get short.** cert-manager and ACME clients renew them by themselves, in place, and expect the server to notice.
- **In a hugr cluster** clients see the certificate of the front, which ends their TLS and reads its own again when it is renewed. The door of a node
  still needs this: its certificate is short, its key is made in the pod, and the front checks it at each new connection. A door that
  keeps the old one is refused by the front once that expires.
- duckdb-acl's other doors, Flight and quack, already follow their files (its spec 140). The door of TDS should do the same, by the same mechanism.

## Design

### The change

- The door holds its pair - both TLS contexts, for TDS 7.x and for TDS 8 - behind one shared pointer. A new pair is made and checked first, then
  the pointer changes. A connection takes the pair when its handshake begins and keeps it, whatever comes later.
- **A pair is judged whole** before anything changes: the certificate with its chain is read, so is the key, and it belongs to the certificate. A pair that
  fails is not taken, and the door keeps the one it has. A chain that breaks off in the middle of a certificate fails too.
- Whether a certificate has expired is not judged, as at the start of a door: it is shown (below).
- Nothing is resumed: the door gives out no session tickets, so an old certificate does not live on in one.

### On its own: files

```sql
CALL tsql_serve('tds://0.0.0.0:1433', cert := '/tls/tls.crt', key := '/tls/tls.key');
```

- The door reads both files again every `tsql_certificate_refresh` seconds (GLOBAL, default 60, read when the door starts; 0 reads them once, as before).
  The rules are those of duckdb-acl: when the content changed, the pair is judged; one that fails is judged once more after another interval, since it
  may have been read between the two writes; only then it is reported, once.
- **Local paths only.** A file that DuckDB reads from elsewhere (`https://`, `s3://`) is read once.
- The files are read past `enable_external_access`: the operator named them when the door started, and nothing a client says changes them.
- A thread of its own does it, which ends with the door. The thread that accepts clients never waits for a disk.

### On its own: a secret

```sql
CREATE SECRET door (TYPE tsql_certificate, CERT '-----BEGIN CERTIFICATE-----...', KEY '-----BEGIN PRIVATE KEY-----...');
CALL tsql_serve('tds://0.0.0.0:1433', secret := 'door');
CREATE OR REPLACE SECRET door (...);   -- the renewed one
```

- For a process that gets its certificate from a program and not from files: no key has to lie on a disk. `secret` is given instead of `cert` and `key`.
- `CREATE SECRET` refuses a pair that does not fit, so a mistake is told to the one who makes it. `duckdb_secrets()` shows the key as `redacted`,
  unless the process was started with `allow_unredacted_secrets`.
- DuckDB tells nobody that a secret was replaced, so the door looks it up at the same interval. A dropped secret changes nothing for a door that
  serves; it is reported.
- `CREATE PERSISTENT SECRET` works as for any secret: DuckDB writes the key to its directory without encryption. The documentation says so.
- The type belongs to tsql. duckdb-acl's doors do not take their certificates from secrets, so there is no type for all of them.

### With a platform: version 7

```cpp
//! A door for the platform: what it does, and its certificate. It may be kept after the door stopped
class TdsDoorControl : public TdsDoorView {
	//! As tsql_serve got them, file:// and https:// too; empty when the certificate comes from a secret
	virtual const string &CertificatePath() const = 0;
	virtual const string &KeyPath() const = 0;
	//! PEM texts; the certificate with its chain. New connections get the pair. False with a reason, and the old one stays: the
	//! pair does not fit, or the door stopped. From any thread, also inside of DoorStarts. Throws nothing
	virtual bool UseCertificate(const string &certificate, const string &key, string &why) = 0;
};

class TdsPlatform {
	virtual bool DoorStarts(const shared_ptr<TdsDoorControl> &door, string &why);
	//! The door is closed and its clients are gone. Once for each door that DoorStarts let start
	virtual void DoorStopped(const shared_ptr<TdsDoorControl> &door) {
	}
	//! Whether the platform follows the files of a door's certificate. Then the door does not. Asked once for each door,
	//! before its DoorStarts
	virtual bool FollowsCertificates() {
		return false;
	}
};
```

- **One follower for each door.** A platform that says so gives its doors the renewed pairs, with the interval, the report and the audit that its other
  doors have. duckdb-acl hands `UseCertificate` to its `DoorCertificateWatcher` as the call that applies a pair. Under any other platform
  the door follows its files itself, so nobody loses it by not knowing of this call. A secret is followed by the door in any case.
- **The paths** let the platform set its follower up in `DoorStarts`, whoever called `tsql_serve`.
- **A platform that follows begins in `DoorStarts`**: it reads the files and calls `UseCertificate` with what it read. The files may have changed since
  the door read them, and a follower that starts from the new content would take it for the one in use.
- **`UseCertificate` takes one lock, that of the pointer**, which is never held while the door calls the platform. So a platform may wait for its follower's
  thread inside `DoorStopped`. After the door stopped the call answers false.
- **`DoorStopped`** comes from a thread of the door and waits for no lock of `tsql_serve`. It also comes when the database is closed. When the
  door did not open after all, since the system gave it no thread, it comes from the thread of `tsql_serve`, before the error.
- In `DoorStopped` the platform may not use the database, which may be closing.
- The control object holds neither the database nor the door, like the view until now.

### What is seen

- `tsql_doors()` gets `certificate_expires` and `certificate_taken` (TIMESTAMPTZ), and `certificate_error`: empty, or why the last renewal was not
  taken - `unreadable`, `certificate_unparsable`, `key_unparsable`, `key_mismatch`, `refused_by_door`, the words of duckdb-acl. `TdsDoorNumbers` has the same.
- DuckDB's log gets a warning for each renewal of its own that was refused, once, with that word and the door's address, and nothing of what was read.

## Enforcement & security

- A bad renewal never closes a door and never leaves it without a certificate. It is never silent either.
- The private key is in no error, no log and no answer of a function. A key read from a file is wiped once the pair is made.
- Without a platform every login has the rights of the process, so a client can replace the secret as it can replace a login's. Under a platform the
  platform decides that statement, as any other. Files are out of a client's reach once `enable_external_access` is off.
- A platform that wants no key in a secret refuses such a door in `DoorStarts`: the paths are empty.
- `UseCertificate` is a call of the process's own code; nothing on the wire leads to it.

## Known limits

- An open connection keeps the certificate it began with, past its expiry too. TLS does not look again. Pools renew their connections by themselves, or not.
- Several doors take a renewal each at its own time, up to an interval apart. Both certificates are valid meanwhile.
- `CREATE OR REPLACE PERSISTENT SECRET` in another process is not seen: DuckDB reads a stored secret once.
- The front of a cluster for TDS is not a part of this. It will end the client's TLS itself, which in TDS 7.x runs inside PRELOGIN, and read its own
  certificate again as it does for Flight and quack.

## Testing

In the door test, with a CA and pairs made by the test; the client reads the serial number of the certificate it is shown:

- files: a renewed pair is taken for new connections, with TDS 7.x and TDS 8, while a query of an open one goes on; the layout of a kubelet, links into
  `..data` that change in one rename; the chain is sent whole after a renewal too;
- a pair with another key, a broken and a missing file: the old one stays, one warning, the error in `tsql_doors()`, and a good pair clears it; a pair read
  between its two writes is not reported; no key in the log;
- after `enable_external_access = false`; with the interval 0 nothing changes;
- a secret: replaced, dropped, of another type, a pair that does not fit; the key is redacted;
- a platform that follows: the door reads no file, `UseCertificate` inside of `DoorStarts` after the files changed, with a bad pair, from another thread while clients sign
  in, while the door stops and after it; `DoorStopped` once, also when it waits for the follower's thread and when
  the door did not open; a platform that does not follow;
- the same under ASan and TSan.

By hand, 2026-12-27: go-mssqldb with a checked certificate over a renewal, with TDS 7.4 and TDS 8; one of an unknown authority was refused by the
client, open connections went on. Still to do: ODBC in the same way, and duckdb-acl's own e2e with cert-manager's layout.

## Alternatives considered

- **Follow files even with duckdb-acl**, and tell it the state: two followers with two reports in one process.
- **`cert` and `key` as PEM texts in `tsql_serve`**: nothing to follow, and the key in the text of one more
  statement. A secret is DuckDB's place for it.
- **A secret that holds paths**: a second way to say what `cert` and `key` say.
- **A function that reads the certificate again** (`tsql_reload`): someone has to call it. The interval needs nobody.
- **Watching files with the system's calls**: three interfaces, unreliable over the links that a kubelet changes. Two small files a minute cost nothing.
- **Only the front renews**: the front itself checks the node's certificate.

## Steps

1. Files, the secret, `tsql_doors()`, the documentation.
2. The contract, version 7.
