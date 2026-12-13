-- The example consumer's work product.
CREATE TABLE upload_receipts (
    job_id TEXT NOT NULL PRIMARY KEY,
    uploaded_bytes BIGINT NOT NULL
);
