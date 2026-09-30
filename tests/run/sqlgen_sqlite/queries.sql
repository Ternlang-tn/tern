-- name: get_user :one
-- One user by id.
SELECT id, name, email, active, score, created FROM users WHERE id = @id;

-- name: list_users :many
SELECT id, name FROM users WHERE active = @active ORDER BY id LIMIT @max;

-- name: create_user :one
INSERT INTO users (name, email) VALUES (@name, NULLIF(@email, '')) RETURNING id;

-- name: rename_user :exec
UPDATE users SET name = @name WHERE id = @id;

-- name: count_users :one
SELECT count(*) AS "n!: int" FROM users;

-- name: user_posts :many
SELECT u.name AS "name!", p.title, p.id AS post_id FROM users u LEFT JOIN posts p ON p.user_id = u.id WHERE u.id = ? ORDER BY p.id;

-- name: add_post :exec
INSERT INTO posts (user_id, title) VALUES (@user_id, @title);

-- name: scores :many
SELECT score FROM users WHERE score > @min:float AND name <> 'it''s @not a param' ORDER BY id;

-- name: set_email :exec
-- None clears it.
UPDATE users SET email = @email? WHERE id = @id;

-- name: all_users :many
SELECT * FROM users ORDER BY id;

-- name: user_named :one
SELECT * FROM users WHERE name = @name;
