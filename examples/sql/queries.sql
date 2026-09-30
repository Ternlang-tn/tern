-- name: add_user :one
INSERT INTO users (name, email) VALUES (@name, @email?) RETURNING id;

-- name: find_user :one
SELECT id, name, email FROM users WHERE id = @id;

-- name: list_users :many
SELECT id, name, email FROM users ORDER BY id;

-- name: set_email :exec
UPDATE users SET email = @email? WHERE id = @id;
