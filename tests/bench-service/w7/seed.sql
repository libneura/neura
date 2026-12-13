-- Run only in the empty, disposable w7 database as schema owner.
BEGIN;
CREATE SCHEMA bench_w7;
CREATE TABLE bench_w7.receipts (
    id integer PRIMARY KEY,
    units integer NOT NULL
);
CREATE TABLE bench_w7.audit (
    id integer PRIMARY KEY REFERENCES bench_w7.receipts (id),
    units integer NOT NULL CHECK (units > 0)
);
REVOKE ALL ON SCHEMA bench_w7 FROM PUBLIC;
GRANT USAGE ON SCHEMA bench_w7 TO w7_writer;
GRANT INSERT ON bench_w7.receipts, bench_w7.audit TO w7_writer;
ALTER ROLE w7_writer IN DATABASE w7 SET statement_timeout = '1s';
COMMIT;
