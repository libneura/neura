-- Disposable localhost database only. Run as the administrative setup role,
-- never as the server's request role. Create the login w2_reader separately.
BEGIN;
CREATE SCHEMA bench_w2;
CREATE TABLE bench_w2.records (
    id integer PRIMARY KEY,
    points bigint NOT NULL,
    balance bigint NOT NULL
);
INSERT INTO bench_w2.records (id, points, balance)
SELECT id, (id::bigint * 17 + 3) % 100003, id::bigint * 29 - 500000
FROM generate_series(0, 65535) AS id;
REVOKE ALL ON SCHEMA bench_w2 FROM PUBLIC;
GRANT USAGE ON SCHEMA bench_w2 TO w2_reader;
GRANT SELECT ON bench_w2.records TO w2_reader;
ALTER ROLE w2_reader IN DATABASE w2 SET statement_timeout = '1s';
ALTER ROLE w2_reader IN DATABASE w2 SET default_transaction_read_only = on;
ANALYZE bench_w2.records;
COMMIT;
