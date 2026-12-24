package main

import (
	"encoding/json"
	"io"
	"net/http"
	"net/http/httptest"
	"path/filepath"
	"regexp"
	"strings"
	"sync"
	"testing"
)

type api struct {
	t      *testing.T
	url    string
	client *http.Client
}

func newAPI(t *testing.T, dbPath string) (*api, func()) {
	t.Helper()
	store, err := OpenStore(dbPath)
	if err != nil {
		t.Fatal(err)
	}
	ts := httptest.NewServer(NewServer(store, []byte("test-secret")))
	client := ts.Client()
	client.CheckRedirect = func(*http.Request, []*http.Request) error { return http.ErrUseLastResponse }
	stop := sync.OnceFunc(func() { ts.Close(); store.Close() })
	t.Cleanup(stop)
	return &api{t, ts.URL, client}, stop
}

// do sends a request and checks the status. It is safe to call from any
// goroutine.
func (a *api) do(method, path, token, body string, want int) (string, http.Header) {
	a.t.Helper()
	req, err := http.NewRequest(method, a.url+path, strings.NewReader(body))
	if err != nil {
		a.t.Error(err)
		return "", nil
	}
	if token != "" {
		req.Header.Set("Authorization", "Bearer "+token)
	}
	res, err := a.client.Do(req)
	if err != nil {
		a.t.Error(err)
		return "", nil
	}
	defer res.Body.Close()
	data, _ := io.ReadAll(res.Body)
	if res.StatusCode != want {
		a.t.Errorf("%s %s %s: status %d, want %d: %s", method, path, body, res.StatusCode, want, data)
	}
	return string(data), res.Header
}

func (a *api) user(email string) string {
	a.t.Helper()
	cred := `{"email":"` + email + `","password":"password1"}`
	a.do("POST", "/api/signup", "", cred, 201)
	body, _ := a.do("POST", "/api/login", "", cred, 200)
	var out struct{ Token string }
	if err := json.Unmarshal([]byte(body), &out); err != nil || out.Token == "" {
		a.t.Fatalf("no token: %q", body)
	}
	return out.Token
}

func (a *api) link(token, slug string) Link {
	a.t.Helper()
	body, _ := a.do("GET", "/api/links/"+slug, token, "", 200)
	var l Link
	if err := json.Unmarshal([]byte(body), &l); err != nil {
		a.t.Fatal(err)
	}
	return l
}

func TestHealthzAndErrors(t *testing.T) {
	a, _ := newAPI(t, filepath.Join(t.TempDir(), "a.db"))
	if body, _ := a.do("GET", "/healthz", "", "", 200); body != "ok" {
		t.Errorf("healthz body %q", body)
	}
	for _, c := range []struct {
		method, path string
		status       int
	}{
		{"GET", "/", 404}, {"GET", "/nope-nope", 404}, {"GET", "/favicon.ico", 404},
		{"GET", "/api/links/", 404}, {"PUT", "/api/links", 405}, {"GET", "/api/signup", 405},
		{"POST", "/abc", 405},
	} {
		if body, _ := a.do(c.method, c.path, "", "", c.status); !strings.Contains(body, `"error"`) {
			t.Errorf("%s %s: body %q", c.method, c.path, body)
		}
	}
}

func TestSignupAndLogin(t *testing.T) {
	a, _ := newAPI(t, filepath.Join(t.TempDir(), "a.db"))
	a.do("POST", "/api/signup", "", `{"email":"Ann@Example.com","password":"password1"}`, 201)
	a.do("POST", "/api/signup", "", `{"email":"ann@example.COM","password":"password1"}`, 409)
	for body, fields := range map[string][]string{
		`{}`: {"email", "password"},
		`{"email":"ann.example.com","password":"password1"}`: {"email"},
		`{"email":"ann@example","password":"short"}`:         {"email", "password"},
		`{"email":"b@example.com","password":"1234567"}`:     {"password"},
	} {
		got, _ := a.do("POST", "/api/signup", "", body, 422)
		var out struct{ Errors map[string]string }
		json.Unmarshal([]byte(got), &out)
		if len(out.Errors) != len(fields) {
			t.Errorf("%s: errors %v, want fields %v", body, out.Errors, fields)
		}
		for _, f := range fields {
			if out.Errors[f] == "" {
				t.Errorf("%s: no error for %s", body, f)
			}
		}
	}
	for _, bad := range []string{``, `{`, `{"email":1}`, `{} x`, `[]`} {
		a.do("POST", "/api/signup", "", bad, 400)
		a.do("POST", "/api/login", "", bad, 400)
	}
	a.do("POST", "/api/login", "", `{"email":"ANN@example.com","password":"password1"}`, 200)
	a.do("POST", "/api/login", "", `{"email":"ann@example.com","password":"password2"}`, 401)
	a.do("POST", "/api/login", "", `{"email":"who@example.com","password":"password1"}`, 401)
}

func TestLongPassword(t *testing.T) {
	hash := hashPassword(strings.Repeat("a", 100))
	if !checkPassword(hash, strings.Repeat("a", 100)) || checkPassword(hash, strings.Repeat("a", 99)) {
		t.Error("long passwords must be hashed in full")
	}
}

func TestAuthRequired(t *testing.T) {
	a, _ := newAPI(t, filepath.Join(t.TempDir(), "a.db"))
	forged, err := issueToken([]byte("other-secret"), 1)
	if err != nil {
		t.Fatal(err)
	}
	unsigned := "eyJhbGciOiJub25lIiwidHlwIjoiSldUIn0.eyJzdWIiOiIxIiwiZXhwIjo5OTk5OTk5OTk5fQ."
	for _, token := range []string{"", "garbage", forged, unsigned} {
		a.do("GET", "/api/links", token, "", 401)
		a.do("POST", "/api/links", token, `{"url":"https://example.com"}`, 401)
		a.do("GET", "/api/links/abc", token, "", 401)
		a.do("DELETE", "/api/links/abc", token, "", 401)
	}
}

func TestLinks(t *testing.T) {
	a, _ := newAPI(t, filepath.Join(t.TempDir(), "a.db"))
	ann, bob := a.user("ann@example.com"), a.user("bob@example.com")

	if body, _ := a.do("GET", "/api/links", ann, "", 200); strings.TrimSpace(body) != "[]" {
		t.Errorf("empty list is %q", body)
	}
	body, _ := a.do("POST", "/api/links", ann, `{"url":"https://example.com/a?x=1&y=2","slug":"first"}`, 201)
	if want := `{"slug":"first","url":"https://example.com/a?x=1&y=2","clicks":0}`; strings.TrimSpace(body) != want {
		t.Errorf("created %s, want %s", body, want)
	}
	body, _ = a.do("POST", "/api/links", ann, `{"url":"http://example.com/b"}`, 201)
	var random Link
	json.Unmarshal([]byte(body), &random)
	if !regexp.MustCompile(`^[a-z0-9]{7}$`).MatchString(random.Slug) {
		t.Errorf("generated slug %q", random.Slug)
	}

	a.do("POST", "/api/links", bob, `{"url":"https://example.com","slug":"first"}`, 409)
	a.do("POST", "/api/links", bob, `{"url":"https://example.com","slug":"healthz"}`, 409)
	for _, bad := range []string{
		`{}`, `{"url":"ftp://x.com"}`, `{"url":"https://"}`, `{"url":"https://x.com/\r\nA: b"}`,
		`{"url":"https://x.com","slug":""}`, `{"url":"https://x.com","slug":"ab"}`,
		`{"url":"https://x.com","slug":"UPPER"}`, `{"url":"https://x.com","slug":"a_b"}`,
		`{"url":"https://x.com","slug":"` + strings.Repeat("a", 33) + `"}`,
	} {
		a.do("POST", "/api/links", ann, bad, 422)
	}
	a.do("POST", "/api/links", ann, `nope`, 400)

	body, _ = a.do("GET", "/api/links", ann, "", 200)
	var list []Link
	json.Unmarshal([]byte(body), &list)
	if len(list) != 2 || list[0].Slug != random.Slug || list[1].Slug != "first" {
		t.Errorf("list is not newest first: %s", body)
	}

	_, header := a.do("GET", "/first", "", "", 302)
	if got := header.Get("Location"); got != "https://example.com/a?x=1&y=2" {
		t.Errorf("Location %q", got)
	}
	a.do("HEAD", "/first", "", "", 302) // not a click
	if l := a.link(ann, "first"); l.Clicks != 1 {
		t.Errorf("clicks = %d, want 1", l.Clicks)
	}

	a.do("GET", "/api/links/first", bob, "", 404)
	a.do("DELETE", "/api/links/first", bob, "", 404)
	a.do("DELETE", "/api/links/first", ann, "", 204)
	a.do("DELETE", "/api/links/first", ann, "", 404)
	a.do("GET", "/api/links/first", ann, "", 404)
	a.do("GET", "/first", "", "", 404)

	// A reused slug starts from zero and points to its new URL.
	a.do("POST", "/api/links", bob, `{"url":"https://example.org","slug":"first"}`, 201)
	if _, h := a.do("GET", "/first", "", "", 302); h.Get("Location") != "https://example.org" {
		t.Errorf("Location %q", h.Get("Location"))
	}
	if l := a.link(bob, "first"); l.Clicks != 1 {
		t.Errorf("clicks = %d, want 1", l.Clicks)
	}
}

func TestConcurrentClicksAreExactAndDurable(t *testing.T) {
	db := filepath.Join(t.TempDir(), "odd ?#% name.db")
	a, stop := newAPI(t, db)
	a.client.Transport.(*http.Transport).MaxIdleConnsPerHost = 64
	token := a.user("ann@example.com")
	slugs := []string{"one", "two", "three"}
	for _, s := range slugs {
		a.do("POST", "/api/links", token, `{"url":"https://example.com/`+s+`","slug":"`+s+`"}`, 201)
	}

	const workers, each = 32, 60
	var wg sync.WaitGroup
	for range workers {
		wg.Go(func() {
			for i := range each {
				s := slugs[i%len(slugs)]
				if _, h := a.do("GET", "/"+s, "", "", 302); h.Get("Location") != "https://example.com/"+s {
					t.Errorf("Location %q for %s", h.Get("Location"), s)
				}
				if i%20 == 0 { // other writes and misses in the same batches
					a.do("GET", "/missing", "", "", 404)
					a.do("POST", "/api/links", token, `{"url":"https://example.com"}`, 201)
				}
			}
		})
	}
	wg.Wait()

	check := func(a *api) {
		t.Helper()
		for _, s := range slugs {
			if l := a.link(token, s); l.Clicks != workers*each/int64(len(slugs)) {
				t.Errorf("%s: clicks = %d, want %d", s, l.Clicks, workers*each/len(slugs))
			}
		}
	}
	check(a)
	stop()
	b, _ := newAPI(t, db)
	check(b)
}
