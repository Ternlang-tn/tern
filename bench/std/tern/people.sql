-- the queries bench/std/tern/pgrows.tn runs, as sqlgen reads them; people_db.tn is generated:
-- tern run /path/to/gen.tn -- people.sql -o people_db.tn   (against the database with pg_setup.sql)

-- name: people_after :many
SELECT id, name, email, score, active FROM people WHERE id > @after ORDER BY id LIMIT @n;
