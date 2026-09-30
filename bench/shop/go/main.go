// shop in Go: the same service as examples/shop (Tern), for the comparison in
// bench/shop/results.md. net/http + pgx (pgxpool) + rueidis + golang-jwt + x/crypto/argon2
// + prometheus/client_golang + log/slog.
package main

import (
	"context"
	"crypto/rand"
	"crypto/subtle"
	"encoding/base64"
	"encoding/json"
	"errors"
	"fmt"
	"log/slog"
	"net"
	"net/http"
	"os"
	"os/signal"
	"strconv"
	"strings"
	"syscall"
	"time"

	"github.com/golang-jwt/jwt/v5"
	"github.com/jackc/pgx/v5"
	"github.com/jackc/pgx/v5/pgxpool"
	"github.com/prometheus/client_golang/prometheus"
	"github.com/prometheus/client_golang/prometheus/promhttp"
	"github.com/redis/rueidis"
	"golang.org/x/crypto/argon2"
)

type App struct {
	db     *pgxpool.Pool
	cache  rueidis.Client
	secret []byte
}

type Product struct {
	ID          int    `json:"id"`
	Name        string `json:"name"`
	Description string `json:"description"`
	PriceCents  int    `json:"price_cents"`
	Stock       int    `json:"stock"`
}

type Order struct {
	ID         int    `json:"id"`
	ProductID  int    `json:"product_id"`
	Qty        int    `json:"qty"`
	TotalCents int    `json:"total_cents"`
	CreatedAt  string `json:"created_at"`
}

func env(k, d string) string {
	if v := os.Getenv(k); v != "" {
		return v
	}
	return d
}

// ---- passwords: Argon2id in the PHC format, OWASP's cost (like Tern's crypto.hash_password)
func hashPassword(pw string) string {
	salt := make([]byte, 16)
	rand.Read(salt)
	h := argon2.IDKey([]byte(pw), salt, 2, 19456, 1, 32)
	b := base64.RawStdEncoding
	return fmt.Sprintf("$argon2id$v=19$m=19456,t=2,p=1$%s$%s", b.EncodeToString(salt), b.EncodeToString(h))
}

func verifyPassword(pw, phc string) bool {
	parts := strings.Split(phc, "$")
	if len(parts) != 6 || parts[1] != "argon2id" {
		return false
	}
	var m, t uint32
	var p uint8
	if _, err := fmt.Sscanf(parts[3], "m=%d,t=%d,p=%d", &m, &t, &p); err != nil {
		return false
	}
	b := base64.RawStdEncoding
	salt, err1 := b.DecodeString(parts[4])
	want, err2 := b.DecodeString(parts[5])
	if err1 != nil || err2 != nil {
		return false
	}
	got := argon2.IDKey([]byte(pw), salt, t, m, p, uint32(len(want)))
	return subtle.ConstantTimeCompare(got, want) == 1
}

// ---- validation, the same rules and messages as the Tern version
type check map[string]string

func (c check) fail(f, m string) {
	if _, ok := c[f]; !ok {
		c[f] = m
	}
}
func (c check) email(f, v string) {
	at := strings.Index(v, "@")
	dom := ""
	if at > 0 {
		dom = v[at+1:]
	}
	if at <= 0 || strings.Contains(dom, "@") || strings.Index(dom, ".") <= 0 || strings.HasSuffix(dom, ".") || strings.Contains(v, " ") {
		c.fail(f, "must be an email address")
	}
}

func writeJSON(w http.ResponseWriter, status int, body []byte) {
	w.Header().Set("Content-Type", "application/json")
	w.WriteHeader(status)
	w.Write(body)
}
func errJSON(w http.ResponseWriter, status int, msg string) {
	b, _ := json.Marshal(map[string]string{"error": msg})
	writeJSON(w, status, b)
}
func problems(w http.ResponseWriter, c check) {
	b, _ := json.Marshal(map[string]any{"errors": c})
	writeJSON(w, 422, b)
}

func clientIP(r *http.Request) string {
	h, _, _ := net.SplitHostPort(r.RemoteAddr)
	return h
}

func (a *App) signup(w http.ResponseWriter, r *http.Request) {
	var s struct{ Email, Name, Password string }
	if json.NewDecoder(r.Body).Decode(&s) != nil {
		errJSON(w, 400, "expected a JSON body")
		return
	}
	c := check{}
	c.email("email", s.Email)
	if len(s.Email) > 200 {
		c.fail("email", "must be at most 200 characters")
	}
	if strings.TrimSpace(s.Name) == "" {
		c.fail("name", "is required")
	}
	if len(s.Name) > 100 {
		c.fail("name", "must be at most 100 characters")
	}
	if len(s.Password) < 8 {
		c.fail("password", "must be at least 8 characters")
	}
	if len(s.Password) > 200 {
		c.fail("password", "must be at most 200 characters")
	}
	if len(c) > 0 {
		problems(w, c)
		return
	}
	hash := hashPassword(s.Password)
	var id int
	err := a.db.QueryRow(r.Context(), "INSERT INTO users (email, name, password_hash) VALUES ($1, $2, $3) ON CONFLICT (email) DO NOTHING RETURNING id",
		strings.ToLower(s.Email), s.Name, hash).Scan(&id)
	if errors.Is(err, pgx.ErrNoRows) {
		errJSON(w, 409, "that email is taken")
		return
	} else if err != nil {
		errJSON(w, 500, "database error")
		return
	}
	writeJSON(w, 201, []byte(fmt.Sprintf(`{"id":%d}`, id)))
}

func (a *App) loginAllowed(ctx context.Context, ip, email string) bool {
	key := "shop:login:" + ip + ":" + email
	res := a.cache.DoMulti(ctx, a.cache.B().Incr().Key(key).Build(), a.cache.B().Expire().Key(key).Seconds(60).Nx().Build())
	n, err := res[0].AsInt64()
	return err != nil || n <= 10
}

func (a *App) login(w http.ResponseWriter, r *http.Request) {
	var l struct{ Email, Password string }
	if json.NewDecoder(r.Body).Decode(&l) != nil {
		errJSON(w, 400, "expected a JSON body")
		return
	}
	email := strings.ToLower(l.Email)
	if !a.loginAllowed(r.Context(), clientIP(r), email) {
		w.Header().Set("Retry-After", "60")
		errJSON(w, 429, "too many login attempts, try again in a minute")
		return
	}
	var id int
	var hash string
	err := a.db.QueryRow(r.Context(), "SELECT id, password_hash FROM users WHERE email = $1", email).Scan(&id, &hash)
	if err != nil || !verifyPassword(l.Password, hash) {
		errJSON(w, 401, "wrong email or password")
		return
	}
	now := time.Now()
	tok, _ := jwt.NewWithClaims(jwt.SigningMethodHS256, jwt.MapClaims{"sub": strconv.Itoa(id), "iat": now.Unix(), "exp": now.Add(24 * time.Hour).Unix()}).SignedString(a.secret)
	b, _ := json.Marshal(map[string]string{"token": tok})
	writeJSON(w, 200, b)
}

func (a *App) listProducts(w http.ResponseWriter, r *http.Request) {
	page, err := strconv.Atoi(r.URL.Query().Get("page"))
	if err != nil || page < 1 {
		page = 1
	}
	if page > 100000 {
		page = 100000
	}
	key := "shop:products:" + strconv.Itoa(page)
	if s, err := a.cache.Do(r.Context(), a.cache.B().Get().Key(key).Build()).ToString(); err == nil {
		writeJSON(w, 200, []byte(s))
		return
	}
	rows, err := a.db.Query(r.Context(), "SELECT id, name, description, price_cents, stock FROM products ORDER BY id LIMIT 20 OFFSET $1", (page-1)*20)
	if err != nil {
		errJSON(w, 500, "database error")
		return
	}
	ps, err := pgx.CollectRows(rows, pgx.RowToStructByPos[Product])
	if err != nil {
		errJSON(w, 500, "database error")
		return
	}
	b, _ := json.Marshal(ps)
	a.cache.Do(r.Context(), a.cache.B().Set().Key(key).Value(string(b)).Ex(10*time.Second).Build())
	writeJSON(w, 200, b)
}

func (a *App) getProduct(w http.ResponseWriter, r *http.Request) {
	id, _ := strconv.Atoi(r.PathValue("id"))
	key := "shop:product:" + strconv.Itoa(id)
	if s, err := a.cache.Do(r.Context(), a.cache.B().Get().Key(key).Build()).ToString(); err == nil {
		writeJSON(w, 200, []byte(s))
		return
	}
	var p Product
	err := a.db.QueryRow(r.Context(), "SELECT id, name, description, price_cents, stock FROM products WHERE id = $1", id).Scan(&p.ID, &p.Name, &p.Description, &p.PriceCents, &p.Stock)
	if err != nil {
		errJSON(w, 404, "no such product")
		return
	}
	b, _ := json.Marshal(p)
	a.cache.Do(r.Context(), a.cache.B().Set().Key(key).Value(string(b)).Ex(30*time.Second).Build())
	writeJSON(w, 200, b)
}

func (a *App) user(r *http.Request) (string, bool) {
	h := r.Header.Get("Authorization")
	if !strings.HasPrefix(h, "Bearer ") {
		return "", false
	}
	t, err := jwt.Parse(strings.TrimSpace(h[7:]), func(t *jwt.Token) (any, error) { return a.secret, nil },
		jwt.WithValidMethods([]string{"HS256"}))
	if err != nil || !t.Valid {
		return "", false
	}
	sub, err := t.Claims.GetSubject()
	return sub, err == nil
}

func unauthorized(w http.ResponseWriter) {
	w.Header().Set("WWW-Authenticate", "Bearer")
	http.Error(w, "unauthorized", 401)
}

func (a *App) createOrder(w http.ResponseWriter, r *http.Request) {
	user, ok := a.user(r)
	if !ok {
		unauthorized(w)
		return
	}
	var o struct {
		ProductID int `json:"product_id"`
		Qty       int `json:"qty"`
	}
	if json.NewDecoder(r.Body).Decode(&o) != nil {
		errJSON(w, 400, "expected a JSON body")
		return
	}
	c := check{}
	if o.ProductID < 1 || o.ProductID > 2000000000 {
		c.fail("product_id", "must be between 1 and 2000000000")
	}
	if o.Qty < 1 || o.Qty > 10 {
		c.fail("qty", "must be between 1 and 10")
	}
	if len(c) > 0 {
		problems(w, c)
		return
	}
	ctx := r.Context()
	tx, err := a.db.Begin(ctx)
	if err != nil {
		errJSON(w, 500, "database error")
		return
	}
	defer tx.Rollback(ctx)
	var price int
	if err := tx.QueryRow(ctx, "UPDATE products SET stock = stock - $1 WHERE id = $2 AND stock >= $1 RETURNING price_cents", o.Qty, o.ProductID).Scan(&price); err != nil {
		errJSON(w, 409, "not enough stock (or no such product)")
		return
	}
	var ord Order
	if err := tx.QueryRow(ctx, "INSERT INTO orders (user_id, product_id, qty, total_cents) VALUES ($1, $2, $3, $4) RETURNING id, product_id, qty, total_cents, created_at::text",
		user, o.ProductID, o.Qty, o.Qty*price).Scan(&ord.ID, &ord.ProductID, &ord.Qty, &ord.TotalCents, &ord.CreatedAt); err != nil {
		errJSON(w, 500, "database error")
		return
	}
	if tx.Commit(ctx) != nil {
		errJSON(w, 500, "database error")
		return
	}
	a.cache.Do(ctx, a.cache.B().Del().Key("shop:product:"+strconv.Itoa(o.ProductID)).Build())
	b, _ := json.Marshal(ord)
	writeJSON(w, 201, b)
}

func (a *App) listOrders(w http.ResponseWriter, r *http.Request) {
	user, ok := a.user(r)
	if !ok {
		unauthorized(w)
		return
	}
	rows, err := a.db.Query(r.Context(), "SELECT id, product_id, qty, total_cents, created_at::text FROM orders WHERE user_id = $1 ORDER BY id DESC LIMIT 20", user)
	if err != nil {
		errJSON(w, 500, "database error")
		return
	}
	os, err := pgx.CollectRows(rows, pgx.RowToStructByPos[Order])
	if err != nil {
		errJSON(w, 500, "database error")
		return
	}
	if os == nil {
		os = []Order{}
	}
	b, _ := json.Marshal(os)
	writeJSON(w, 200, b)
}

// ---- metrics and the access log, like Tern's r.metrics and access_log
var (
	reqs = prometheus.NewCounterVec(prometheus.CounterOpts{Name: "http_requests_total"}, []string{"route", "method", "status"})
	lat  = prometheus.NewHistogramVec(prometheus.HistogramOpts{Name: "http_request_duration_seconds",
		Buckets: []float64{0.001, 0.0025, 0.005, 0.01, 0.025, 0.05, 0.1, 0.25, 0.5, 1, 2.5, 5, 10}}, []string{"route", "method", "status"})
)

type recorder struct {
	http.ResponseWriter
	status int
}

func (r *recorder) WriteHeader(s int) { r.status = s; r.ResponseWriter.WriteHeader(s) }

func observe(next http.Handler) http.Handler {
	return http.HandlerFunc(func(w http.ResponseWriter, r *http.Request) {
		start := time.Now()
		rec := &recorder{w, 200}
		next.ServeHTTP(rec, r)
		d := time.Since(start)
		st := strconv.Itoa(rec.status)
		reqs.WithLabelValues(r.Pattern, r.Method, st).Inc()
		lat.WithLabelValues(r.Pattern, r.Method, st).Observe(d.Seconds())
		slog.Info("request", "method", r.Method, "path", r.URL.Path, "status", rec.status, "ms", float64(d.Microseconds())/1000, "ip", clientIP(r))
	})
}

func migrate(ctx context.Context, db *pgxpool.Pool) error {
	for _, s := range []string{
		"CREATE TABLE IF NOT EXISTS users (id serial PRIMARY KEY, email text UNIQUE NOT NULL, name text NOT NULL, password_hash text NOT NULL, created_at timestamptz NOT NULL DEFAULT now())",
		"CREATE TABLE IF NOT EXISTS products (id serial PRIMARY KEY, name text NOT NULL, description text NOT NULL, price_cents int NOT NULL, stock int NOT NULL)",
		"CREATE TABLE IF NOT EXISTS orders (id serial PRIMARY KEY, user_id int NOT NULL REFERENCES users(id), product_id int NOT NULL REFERENCES products(id), qty int NOT NULL, total_cents int NOT NULL, created_at timestamptz NOT NULL DEFAULT now())",
		"CREATE INDEX IF NOT EXISTS orders_user ON orders (user_id, id DESC)",
	} {
		if _, err := db.Exec(ctx, s); err != nil {
			return err
		}
	}
	var n int
	db.QueryRow(ctx, "SELECT count(*) FROM products").Scan(&n)
	if n == 0 {
		_, err := db.Exec(ctx, "INSERT INTO products (name, description, price_cents, stock) SELECT 'Product ' || i, 'A fine product, number ' || i, 100 + (i * 37) % 9900, 1000000 FROM generate_series(1, 1000) i")
		return err
	}
	return nil
}

func main() {
	level := slog.LevelInfo
	if os.Getenv("SHOP_LOG_LEVEL") == "warn" {
		level = slog.LevelWarn
	}
	slog.SetDefault(slog.New(slog.NewTextHandler(os.Stderr, &slog.HandlerOptions{Level: level})))
	ctx := context.Background()
	cfg, err := pgxpool.ParseConfig(env("SHOP_DB", "postgres://postgres:tern@127.0.0.1:55432/postgres"))
	if err != nil {
		panic(err)
	}
	cfg.MaxConns = int32(atoi(env("SHOP_DB_POOL", "16")))
	db, err := pgxpool.NewWithConfig(ctx, cfg)
	if err != nil {
		panic(err)
	}
	if err := migrate(ctx, db); err != nil {
		slog.Error("migration failed", "err", err)
		os.Exit(1)
	}
	raddr := strings.TrimPrefix(env("SHOP_REDIS", "redis://127.0.0.1:56379/3"), "redis://")
	dbn := 0
	if i := strings.Index(raddr, "/"); i >= 0 {
		dbn = atoi(raddr[i+1:])
		raddr = raddr[:i]
	}
	cache, err := rueidis.NewClient(rueidis.ClientOption{InitAddress: []string{raddr}, SelectDB: dbn, DisableCache: true})
	if err != nil {
		panic(err)
	}
	a := &App{db, cache, []byte(env("SHOP_SECRET", "dev-only-secret-change-me"))}
	prometheus.MustRegister(reqs, lat)
	mux := http.NewServeMux()
	mux.HandleFunc("GET /healthz", func(w http.ResponseWriter, r *http.Request) { w.Write([]byte("ok")) })
	mux.HandleFunc("POST /api/signup", a.signup)
	mux.HandleFunc("POST /api/login", a.login)
	mux.HandleFunc("GET /api/products", a.listProducts)
	mux.HandleFunc("GET /api/products/{id}", a.getProduct)
	mux.HandleFunc("POST /api/orders", a.createOrder)
	mux.HandleFunc("GET /api/orders", a.listOrders)
	mux.Handle("GET /metrics", promhttp.Handler())
	mux.Handle("GET /", http.FileServer(http.Dir(env("SHOP_PUBLIC", "public"))))
	srv := &http.Server{Addr: ":" + env("SHOP_PORT", "8080"), Handler: observe(mux)}
	ctx2, stop := signal.NotifyContext(ctx, syscall.SIGINT, syscall.SIGTERM)
	defer stop()
	go func() {
		<-ctx2.Done()
		sctx, cancel := context.WithTimeout(context.Background(), 10*time.Second)
		defer cancel()
		srv.Shutdown(sctx)
	}()
	slog.Info("starting", "port", env("SHOP_PORT", "8080"))
	if err := srv.ListenAndServe(); err != nil && err != http.ErrServerClosed {
		panic(err)
	}
	db.Close()
	cache.Close()
	slog.Info("stopped")
}

func atoi(s string) int { n, _ := strconv.Atoi(s); return n }
