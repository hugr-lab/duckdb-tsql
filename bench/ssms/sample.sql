-- A database with one of everything Object Explorer has a folder for
IF DB_ID('shop') IS NULL CREATE DATABASE shop;
GO
USE shop;
GO
IF OBJECT_ID('dbo.customers') IS NOT NULL SET NOEXEC ON;
GO
CREATE SCHEMA sales;
GO
CREATE TYPE dbo.code FROM varchar(10) NOT NULL;
GO
CREATE TYPE dbo.id_list AS TABLE (id int NOT NULL PRIMARY KEY);
GO
CREATE SEQUENCE dbo.numbers AS bigint START WITH 1;
GO
CREATE TABLE dbo.customers (id int IDENTITY NOT NULL CONSTRAINT pk_customers PRIMARY KEY, name nvarchar(50) NOT NULL,
  code dbo.code, born date NULL, upper_name AS UPPER(name), CONSTRAINT uq_code UNIQUE (code));
CREATE TABLE sales.orders (id int NOT NULL CONSTRAINT pk_orders PRIMARY KEY, customer_id int NOT NULL CONSTRAINT fk_customer
  REFERENCES dbo.customers (id), amount decimal(18, 4) NOT NULL CONSTRAINT ck_amount CHECK (amount >= 0), made datetime2(3) NOT NULL
  CONSTRAINT df_made DEFAULT SYSUTCDATETIME(), note varchar(max) NULL);
CREATE INDEX ix_customer ON sales.orders (customer_id) INCLUDE (amount);
CREATE STATISTICS st_amount ON sales.orders (amount);
INSERT INTO dbo.customers (name, code) VALUES (N'one', 'A'), (N'two', 'B');
INSERT INTO sales.orders (id, customer_id, amount) VALUES (1, 1, 10), (2, 2, 20.5);
GO
CREATE VIEW sales.totals AS SELECT customer_id, SUM(amount) AS total FROM sales.orders GROUP BY customer_id;
GO
CREATE PROCEDURE dbo.add_customer @name nvarchar(50), @id int OUTPUT AS INSERT INTO dbo.customers (name, code) VALUES (@name, @name);
GO
CREATE FUNCTION dbo.twice (@x int) RETURNS int AS BEGIN RETURN @x * 2 END;
GO
CREATE FUNCTION sales.of_customer (@id int) RETURNS TABLE AS RETURN SELECT id, amount FROM sales.orders WHERE customer_id = @id;
GO
CREATE TRIGGER sales.on_order ON sales.orders AFTER INSERT AS SET NOCOUNT ON;
GO
CREATE SYNONYM dbo.o FOR sales.orders;
GO
CREATE ROLE readers;
GO
SET NOEXEC OFF;
GO
