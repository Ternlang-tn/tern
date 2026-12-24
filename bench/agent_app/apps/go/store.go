package main

import (
	"context"
	"database/sql"
	"errors"
	"fmt"
	"runtime"
	"strings"
	"sync"

	"github.com/mattn/go-sqlite3"
)

var (
	ErrNotFound = errors.New("not found")
	ErrTaken    = errors.New("already taken")
	errClosed   = errors.New("store is closed")
)

// maxBatch bounds how many clicks one transaction commits.
const maxBatch = 1024

const schema = `
CREATE TABLE IF NOT EXISTS users (
	id            INTEGER PRIMARY KEY AUTOINCREMENT,
	email         TEXT NOT NULL UNIQUE,
	password_hash TEXT NOT NULL
);
CREATE TABLE IF NOT EXISTS links (
	id      INTEGER PRIMARY KEY AUTOINCREMENT,
	user_id INTEGER NOT NULL REFERENCES users(id),
	slug    TEXT NOT NULL UNIQUE,
	url     TEXT NOT NULL,
	clicks  INTEGER NOT NULL DEFAULT 0
);
CREATE INDEX IF NOT EXISTS links_by_user ON links(user_id, id);
`

type Link struct {
	Slug   string `json:"slug"`
	URL    string `json:"url"`
	Clicks int64  `json:"clicks"`
}

// Store holds one writer connection, so writes queue in Go instead of
// contending for SQLite's lock, and a pool of readers that WAL lets run
// alongside it.
type Store struct {
	write *sql.DB
	read  *sql.DB
	click *sql.Stmt

	clicks    chan *clickReq
	stop      chan struct{}
	done      chan struct{}
	closeOnce sync.Once
}

type clickReq struct {
	slug  string
	url   string
	err   error
	ready chan struct{}
}

func dsn(path, params string) string {
	esc := strings.NewReplacer("%", "%25", "?", "%3f", "#", "%23").Replace(path)
	return "file:" + esc + "?_busy_timeout=5000&_foreign_keys=1&_synchronous=NORMAL" + params
}

func OpenStore(path string) (*Store, error) {
	write, err := sql.Open("sqlite3", dsn(path, "&_journal_mode=WAL&_txlock=immediate"))
	if err != nil {
		return nil, err
	}
	write.SetMaxOpenConns(1)
	if _, err := write.Exec(schema); err != nil {
		write.Close()
		return nil, fmt.Errorf("opening %s: %w", path, err)
	}
	click, err := write.Prepare(`UPDATE links SET clicks = clicks + ? WHERE slug = ? RETURNING url`)
	if err != nil {
		write.Close()
		return nil, err
	}
	read, err := sql.Open("sqlite3", dsn(path, "&_query_only=1"))
	if err != nil {
		write.Close()
		return nil, err
	}
	conns := max(4, runtime.GOMAXPROCS(0))
	read.SetMaxOpenConns(conns)
	read.SetMaxIdleConns(conns)

	s := &Store{
		write:  write,
		read:   read,
		click:  click,
		clicks: make(chan *clickReq, maxBatch),
		stop:   make(chan struct{}),
		done:   make(chan struct{}),
	}
	go s.clickLoop()
	return s, nil
}

func (s *Store) Close() error {
	var err error
	s.closeOnce.Do(func() {
		close(s.stop)
		<-s.done
		err = errors.Join(s.read.Close(), s.click.Close(), s.write.Close())
	})
	return err
}

// Click counts one visit to slug and returns its URL. It returns only after the
// count is committed.
func (s *Store) Click(slug string) (string, error) {
	req := &clickReq{slug: slug, ready: make(chan struct{})}
	select {
	case s.clicks <- req:
	case <-s.stop:
		return "", errClosed
	}
	select {
	case <-req.ready:
	case <-s.done:
		// The loop may have answered just before it exited.
		select {
		case <-req.ready:
		default:
			return "", errClosed
		}
	}
	return req.url, req.err
}

// clickLoop is a group commit: whatever queued up while the previous
// transaction was committing goes into the next one. There is no timer, so an
// idle server adds no delay, and batches grow with load.
func (s *Store) clickLoop() {
	defer close(s.done)
	batch := make([]*clickReq, 0, maxBatch)
	for {
		select {
		case req := <-s.clicks:
			batch = append(batch[:0], req)
		case <-s.stop:
			return
		}
		// Let handlers that are already runnable join this batch.
		runtime.Gosched()
	fill:
		for len(batch) < maxBatch {
			select {
			case req := <-s.clicks:
				batch = append(batch, req)
			default:
				break fill
			}
		}
		s.commitClicks(batch)
		clear(batch)
	}
}

func (s *Store) commitClicks(batch []*clickReq) {
	counts := make(map[string]int, len(batch))
	for _, r := range batch {
		counts[r.slug]++
	}
	urls, err := s.addClicks(counts)
	for _, r := range batch {
		if err != nil {
			r.err = err
		} else if url, ok := urls[r.slug]; ok {
			r.url = url
		} else {
			r.err = ErrNotFound
		}
		close(r.ready)
	}
}

// addClicks adds the counts in one transaction and returns the URL of every
// slug that exists.
func (s *Store) addClicks(counts map[string]int) (map[string]string, error) {
	tx, err := s.write.BeginTx(context.Background(), nil)
	if err != nil {
		return nil, err
	}
	defer tx.Rollback()
	stmt := tx.Stmt(s.click)
	defer stmt.Close()
	urls := make(map[string]string, len(counts))
	for slug, n := range counts {
		var url string
		switch err := stmt.QueryRow(n, slug).Scan(&url); {
		case errors.Is(err, sql.ErrNoRows):
		case err != nil:
			return nil, err
		default:
			urls[slug] = url
		}
	}
	return urls, tx.Commit()
}

// Lookup returns the URL for slug without counting a click.
func (s *Store) Lookup(ctx context.Context, slug string) (string, error) {
	var url string
	err := s.read.QueryRowContext(ctx, `SELECT url FROM links WHERE slug = ?`, slug).Scan(&url)
	if errors.Is(err, sql.ErrNoRows) {
		return "", ErrNotFound
	}
	return url, err
}

func isUnique(err error) bool {
	var se sqlite3.Error
	return errors.As(err, &se) && se.ExtendedCode == sqlite3.ErrConstraintUnique
}

func (s *Store) CreateUser(ctx context.Context, email, hash string) (int64, error) {
	res, err := s.write.ExecContext(ctx, `INSERT INTO users (email, password_hash) VALUES (?, ?)`, email, hash)
	if isUnique(err) {
		return 0, ErrTaken
	}
	if err != nil {
		return 0, err
	}
	return res.LastInsertId()
}

func (s *Store) UserByEmail(ctx context.Context, email string) (id int64, hash string, err error) {
	err = s.read.QueryRowContext(ctx, `SELECT id, password_hash FROM users WHERE email = ?`, email).Scan(&id, &hash)
	if errors.Is(err, sql.ErrNoRows) {
		err = ErrNotFound
	}
	return
}

func (s *Store) CreateLink(ctx context.Context, userID int64, slug, url string) error {
	_, err := s.write.ExecContext(ctx, `INSERT INTO links (user_id, slug, url) VALUES (?, ?, ?)`, userID, slug, url)
	if isUnique(err) {
		return ErrTaken
	}
	return err
}

func (s *Store) Links(ctx context.Context, userID int64) ([]Link, error) {
	rows, err := s.read.QueryContext(ctx, `SELECT slug, url, clicks FROM links WHERE user_id = ? ORDER BY id DESC`, userID)
	if err != nil {
		return nil, err
	}
	defer rows.Close()
	links := []Link{}
	for rows.Next() {
		var l Link
		if err := rows.Scan(&l.Slug, &l.URL, &l.Clicks); err != nil {
			return nil, err
		}
		links = append(links, l)
	}
	return links, rows.Err()
}

func (s *Store) Link(ctx context.Context, userID int64, slug string) (Link, error) {
	var l Link
	err := s.read.QueryRowContext(ctx, `SELECT slug, url, clicks FROM links WHERE slug = ? AND user_id = ?`, slug, userID).
		Scan(&l.Slug, &l.URL, &l.Clicks)
	if errors.Is(err, sql.ErrNoRows) {
		err = ErrNotFound
	}
	return l, err
}

func (s *Store) DeleteLink(ctx context.Context, userID int64, slug string) error {
	res, err := s.write.ExecContext(ctx, `DELETE FROM links WHERE slug = ? AND user_id = ?`, slug, userID)
	if err != nil {
		return err
	}
	n, err := res.RowsAffected()
	if err == nil && n == 0 {
		return ErrNotFound
	}
	return err
}
