CREATE TYPE mood AS ENUM ('happy', 'sad', 'so_so');
CREATE TABLE users (
    id bigserial PRIMARY KEY,
    name text NOT NULL,
    email text,
    mood mood,
    active bool NOT NULL DEFAULT true,
    score numeric,
    created timestamptz NOT NULL DEFAULT now()
);
CREATE TABLE posts (id serial PRIMARY KEY, user_id bigint NOT NULL REFERENCES users, title text NOT NULL);
