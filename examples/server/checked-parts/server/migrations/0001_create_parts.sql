CREATE TABLE parts (
    id BIGINT NOT NULL PRIMARY KEY,
    code TEXT NOT NULL UNIQUE,
    quantity INTEGER NOT NULL CHECK (quantity >= 0)
);
INSERT INTO parts (id, code, quantity) VALUES (1, 'bolt', 0);
