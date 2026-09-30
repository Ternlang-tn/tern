-- the table bench/std/*/pg.* query (TechEmpower's World table)
DROP TABLE IF EXISTS world;
CREATE TABLE world (id int PRIMARY KEY, randomnumber int NOT NULL);
INSERT INTO world SELECT i, (random() * 9999)::int + 1 FROM generate_series(1, 10000) i;

-- the table bench/std/*/pgrows.* page through: text, nullable text and float, bool
DROP TABLE IF EXISTS people;
CREATE TABLE people (id bigint PRIMARY KEY, name text NOT NULL, email text, score float8, active bool NOT NULL);
INSERT INTO people SELECT i, 'person ' || i, CASE WHEN i % 2 = 0 THEN 'p' || i || '@example.com' END,
    CASE WHEN i % 3 <> 0 THEN i * 0.25 END, i % 5 <> 0 FROM generate_series(1, 10000) i;
