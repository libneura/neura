-- Run as the separate read-only observer after workload connections have
-- stopped. Warmup uses IDs >= 50,000,000 and a separate verification pass.
COPY (
    SELECT COALESCE(r.id, a.id) AS id, r.units AS receipt_units, a.units AS audit_units
    FROM bench_w7.receipts AS r FULL OUTER JOIN bench_w7.audit AS a ON a.id = r.id
    WHERE COALESCE(r.id, a.id) < 50000000
    ORDER BY 1
) TO STDOUT WITH (FORMAT csv, HEADER true);
