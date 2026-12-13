-- Std.App.Jobs and Std.App.Uploads share the application's SQL database.
-- A job is due when run_after (Unix seconds) has passed; a failed attempt counts in attempts and pushes
-- run_after back. A job that fails its last attempt moves to neura_failed_jobs.
CREATE TABLE neura_jobs (
    id TEXT NOT NULL PRIMARY KEY,
    kind TEXT NOT NULL,
    payload TEXT NOT NULL,
    attempts INTEGER NOT NULL DEFAULT 0 CHECK (attempts >= 0),
    run_after BIGINT NOT NULL DEFAULT 0,
    last_error TEXT
);

CREATE INDEX neura_jobs_due ON neura_jobs (run_after, id);

-- Dead letters: inspect, then delete or enqueue again by hand. An ID can fail more than once.
CREATE TABLE neura_failed_jobs (
    id TEXT NOT NULL,
    kind TEXT NOT NULL,
    payload TEXT NOT NULL,
    attempts INTEGER NOT NULL,
    last_error TEXT NOT NULL,
    failed_at BIGINT NOT NULL
);

CREATE INDEX neura_failed_jobs_id ON neura_failed_jobs (id);

-- Uploads.store writes its chunks in short transactions under a staged row with an ID of its own
-- (staged = TRUE), then publishes them under the key; download ignores staged rows, and Uploads.reclaim removes
-- abandoned ones by staged_at (Unix seconds).
CREATE TABLE neura_uploads (
    id TEXT NOT NULL PRIMARY KEY,
    size_bytes BIGINT NOT NULL CHECK (size_bytes >= 0),
    staged BOOLEAN NOT NULL DEFAULT FALSE,
    staged_at BIGINT NOT NULL DEFAULT 0
);

CREATE INDEX neura_uploads_staged ON neura_uploads (staged, staged_at);

CREATE TABLE neura_upload_chunks (
    upload_id TEXT NOT NULL REFERENCES neura_uploads(id) ON DELETE CASCADE,
    offset_bytes BIGINT NOT NULL CHECK (offset_bytes >= 0),
    data BYTEA NOT NULL,
    PRIMARY KEY (upload_id, offset_bytes)
);
