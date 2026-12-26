-- What the door on the VM serves. door.ps1 puts the password in
SET memory_limit = '4GB';
LOAD 'C:/bench/door/tsql.duckdb_extension';
CREATE SECRET reader (TYPE tsql_login, USER 'reader', PASSWORD '__PASSWORD__');
ATTACH ':memory:' AS shop;
CREATE TABLE shop.customers AS SELECT * FROM (VALUES (1, 'one'), (2, 'два')) v(id, name);
CREATE TABLE shop.numbers AS SELECT range::INTEGER AS id, range % 10 AS kind, (range / 4)::DECIMAL(18, 4) AS amount FROM range(100000);
CREATE VIEW shop.totals AS SELECT kind, sum(amount) AS total FROM shop.numbers GROUP BY kind;
CREATE SCHEMA shop.sales; CREATE SCHEMA shop.sales.eu; CREATE SCHEMA shop.archive; CREATE SCHEMA shop.archive.eu;
CREATE TABLE shop.sales.orders AS SELECT 1 AS id, 10::DECIMAL(18, 4) AS amount;
CREATE TABLE shop.sales.eu.orders AS SELECT 2 AS id, 20.5::DECIMAL(18, 4) AS amount, 'eu' AS place;
CREATE TABLE shop.archive.eu.orders AS SELECT 'another' AS other;
CREATE TABLE shop.target (id INTEGER, name VARCHAR, amount DECIMAL(18, 4));
ATTACH ':memory:' AS mart;
CREATE TABLE mart.kinds AS SELECT range AS kind, 'kind ' || range AS name FROM range(10);
CALL tsql_serve('tds://127.0.0.1:14330', cert := 'C:/bench/door/cert.pem', key := 'C:/bench/door/key.pem');
