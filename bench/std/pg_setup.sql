-- the table bench/std/*/pg.* query (TechEmpower's World table)
DROP TABLE IF EXISTS world;
CREATE TABLE world (id int PRIMARY KEY, randomnumber int NOT NULL);
INSERT INTO world SELECT i, (random() * 9999)::int + 1 FROM generate_series(1, 10000) i;
