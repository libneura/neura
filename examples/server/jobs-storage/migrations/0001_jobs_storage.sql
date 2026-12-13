-- Std.App.Jobs and Std.App.Uploads share the application's SQL database.
CREATE TABLE neura_jobs (
    id TEXT NOT NULL PRIMARY KEY,
    kind TEXT NOT NULL,
    payload TEXT NOT NULL
);

CREATE TABLE neura_uploads (
    id TEXT NOT NULL PRIMARY KEY,
    size_bytes BIGINT NOT NULL CHECK (size_bytes >= 0)
);

CREATE TABLE neura_upload_chunks (
    upload_id TEXT NOT NULL REFERENCES neura_uploads(id) ON DELETE CASCADE,
    offset_bytes BIGINT NOT NULL CHECK (offset_bytes >= 0),
    data BYTEA NOT NULL,
    PRIMARY KEY (upload_id, offset_bytes)
);
