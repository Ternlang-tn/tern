package main

import (
	"crypto/rand"
	"encoding/json"
	"errors"
	"io"
	"log"
	"net/http"
	"strings"
	"unicode"
	"unicode/utf8"
)

const (
	maxBody  = 64 << 10
	maxURL   = 8 << 10
	maxEmail = 254
)

type Server struct {
	store  *Store
	secret []byte
	// dummyHash is checked for unknown emails, so that login takes as long for
	// them as for a wrong password.
	dummyHash string
}

func NewServer(store *Store, secret []byte) *Server {
	return &Server{store: store, secret: secret, dummyHash: hashPassword("dummy password")}
}

// ServeHTTP routes by hand: it keeps the redirect path short and makes every
// error, including 404 and 405, JSON.
func (s *Server) ServeHTTP(w http.ResponseWriter, r *http.Request) {
	path := r.URL.Path
	switch path {
	case "/healthz":
		if allow(w, r, http.MethodGet, http.MethodHead) {
			w.Header().Set("Content-Type", "text/plain; charset=utf-8")
			io.WriteString(w, "ok")
		}
	case "/api/signup":
		if allow(w, r, http.MethodPost) {
			s.signup(w, r)
		}
	case "/api/login":
		if allow(w, r, http.MethodPost) {
			s.login(w, r)
		}
	case "/api/links":
		if !allow(w, r, http.MethodGet, http.MethodPost) {
			return
		}
		userID, ok := s.authenticate(w, r)
		if !ok {
			return
		}
		if r.Method == http.MethodPost {
			s.createLink(w, r, userID)
		} else {
			s.listLinks(w, r, userID)
		}
	default:
		if slug, ok := strings.CutPrefix(path, "/api/links/"); ok && slug != "" && !strings.Contains(slug, "/") {
			s.oneLink(w, r, slug)
			return
		}
		if slug := strings.TrimPrefix(path, "/"); validSlug(slug) {
			if allow(w, r, http.MethodGet, http.MethodHead) {
				s.redirect(w, r, slug)
			}
			return
		}
		writeError(w, http.StatusNotFound, "not found")
	}
}

func (s *Server) redirect(w http.ResponseWriter, r *http.Request, slug string) {
	var url string
	var err error
	if r.Method == http.MethodHead {
		url, err = s.store.Lookup(r.Context(), slug)
	} else {
		url, err = s.store.Click(slug)
	}
	if err != nil {
		writeStoreError(w, err)
		return
	}
	w.Header().Set("Location", url)
	w.WriteHeader(http.StatusFound)
}

func (s *Server) signup(w http.ResponseWriter, r *http.Request) {
	var in struct {
		Email    string `json:"email"`
		Password string `json:"password"`
	}
	if !readJSON(w, r, &in) {
		return
	}
	fields := map[string]string{}
	if !validEmail(in.Email) {
		fields["email"] = "must be an email address"
	}
	if utf8.RuneCountInString(in.Password) < 8 {
		fields["password"] = "must be at least 8 characters"
	}
	if len(fields) > 0 {
		writeFields(w, fields)
		return
	}
	id, err := s.store.CreateUser(r.Context(), strings.ToLower(in.Email), hashPassword(in.Password))
	if errors.Is(err, ErrTaken) {
		writeError(w, http.StatusConflict, "email is already taken")
		return
	}
	if err != nil {
		writeStoreError(w, err)
		return
	}
	writeJSON(w, http.StatusCreated, map[string]int64{"id": id})
}

func (s *Server) login(w http.ResponseWriter, r *http.Request) {
	var in struct {
		Email    string `json:"email"`
		Password string `json:"password"`
	}
	if !readJSON(w, r, &in) {
		return
	}
	id, hash, err := s.store.UserByEmail(r.Context(), strings.ToLower(in.Email))
	found := err == nil
	if errors.Is(err, ErrNotFound) {
		hash = s.dummyHash
	} else if err != nil {
		writeStoreError(w, err)
		return
	}
	if !checkPassword(hash, in.Password) || !found {
		writeError(w, http.StatusUnauthorized, "wrong email or password")
		return
	}
	token, err := issueToken(s.secret, id)
	if err != nil {
		writeStoreError(w, err)
		return
	}
	writeJSON(w, http.StatusOK, map[string]string{"token": token})
}

func (s *Server) authenticate(w http.ResponseWriter, r *http.Request) (int64, bool) {
	scheme, token, ok := strings.Cut(r.Header.Get("Authorization"), " ")
	if ok && strings.EqualFold(scheme, "Bearer") {
		if id, err := parseToken(s.secret, token); err == nil {
			return id, true
		}
	}
	w.Header().Set("WWW-Authenticate", "Bearer")
	writeError(w, http.StatusUnauthorized, "a valid bearer token is required")
	return 0, false
}

func (s *Server) createLink(w http.ResponseWriter, r *http.Request, userID int64) {
	var in struct {
		URL  string  `json:"url"`
		Slug *string `json:"slug"`
	}
	if !readJSON(w, r, &in) {
		return
	}
	fields := map[string]string{}
	if !validURL(in.URL) {
		fields["url"] = "must be a URL starting with http:// or https://"
	}
	if in.Slug != nil && !validSlug(*in.Slug) {
		fields["slug"] = "must be 3 to 32 characters of a-z, 0-9 and -"
	}
	if len(fields) > 0 {
		writeFields(w, fields)
		return
	}

	var slug string
	var err error
	if in.Slug != nil {
		slug = *in.Slug
		if slug == "healthz" { // shadowed by GET /healthz
			err = ErrTaken
		} else {
			err = s.store.CreateLink(r.Context(), userID, slug, in.URL)
		}
	} else {
		for range 5 {
			if slug = randomSlug(); slug == "healthz" {
				continue
			}
			err = s.store.CreateLink(r.Context(), userID, slug, in.URL)
			if !errors.Is(err, ErrTaken) {
				break
			}
		}
		if errors.Is(err, ErrTaken) {
			err = errors.New("could not generate a free slug")
		}
	}
	if errors.Is(err, ErrTaken) {
		writeError(w, http.StatusConflict, "slug is already taken")
		return
	}
	if err != nil {
		writeStoreError(w, err)
		return
	}
	writeJSON(w, http.StatusCreated, Link{Slug: slug, URL: in.URL})
}

func (s *Server) listLinks(w http.ResponseWriter, r *http.Request, userID int64) {
	links, err := s.store.Links(r.Context(), userID)
	if err != nil {
		writeStoreError(w, err)
		return
	}
	writeJSON(w, http.StatusOK, links)
}

func (s *Server) oneLink(w http.ResponseWriter, r *http.Request, slug string) {
	if !allow(w, r, http.MethodGet, http.MethodDelete) {
		return
	}
	userID, ok := s.authenticate(w, r)
	if !ok {
		return
	}
	if r.Method == http.MethodDelete {
		if err := s.store.DeleteLink(r.Context(), userID, slug); err != nil {
			writeStoreError(w, err)
			return
		}
		w.WriteHeader(http.StatusNoContent)
		return
	}
	link, err := s.store.Link(r.Context(), userID, slug)
	if err != nil {
		writeStoreError(w, err)
		return
	}
	writeJSON(w, http.StatusOK, link)
}

func validEmail(email string) bool {
	at := strings.LastIndexByte(email, '@')
	return at >= 0 && len(email) <= maxEmail && strings.Contains(email[at+1:], ".")
}

func validURL(u string) bool {
	rest, ok := strings.CutPrefix(u, "http://")
	if !ok {
		rest, ok = strings.CutPrefix(u, "https://")
	}
	return ok && rest != "" && !strings.HasPrefix(rest, "/") && len(u) <= maxURL &&
		strings.IndexFunc(u, unicode.IsControl) < 0
}

func validSlug(slug string) bool {
	if len(slug) < 3 || len(slug) > 32 {
		return false
	}
	for i := range len(slug) {
		if c := slug[i]; (c < 'a' || c > 'z') && (c < '0' || c > '9') && c != '-' {
			return false
		}
	}
	return true
}

const slugAlphabet = "abcdefghijklmnopqrstuvwxyz0123456789"

func randomSlug() string {
	// Bytes from 252 up are rejected to keep the 36 characters equally likely.
	const limit = 256 - 256%len(slugAlphabet)
	slug := make([]byte, 0, 7)
	var buf [16]byte
	for {
		rand.Read(buf[:])
		for _, b := range buf {
			if int(b) < limit {
				slug = append(slug, slugAlphabet[int(b)%len(slugAlphabet)])
				if len(slug) == cap(slug) {
					return string(slug)
				}
			}
		}
	}
}

func allow(w http.ResponseWriter, r *http.Request, methods ...string) bool {
	for _, m := range methods {
		if r.Method == m {
			return true
		}
	}
	w.Header().Set("Allow", strings.Join(methods, ", "))
	writeError(w, http.StatusMethodNotAllowed, "method not allowed")
	return false
}

// readJSON decodes the body into v, answering the request itself on failure.
func readJSON(w http.ResponseWriter, r *http.Request, v any) bool {
	body, err := io.ReadAll(http.MaxBytesReader(w, r.Body, maxBody))
	if err != nil {
		var tooLarge *http.MaxBytesError
		if errors.As(err, &tooLarge) {
			writeError(w, http.StatusRequestEntityTooLarge, "request body is too large")
		} else {
			writeError(w, http.StatusBadRequest, "could not read the request body")
		}
		return false
	}
	if err := json.Unmarshal(body, v); err != nil {
		writeError(w, http.StatusBadRequest, "malformed JSON body")
		return false
	}
	return true
}

func writeJSON(w http.ResponseWriter, status int, v any) {
	w.Header().Set("Content-Type", "application/json")
	w.WriteHeader(status)
	enc := json.NewEncoder(w)
	enc.SetEscapeHTML(false)
	if err := enc.Encode(v); err != nil {
		log.Printf("writing response: %v", err)
	}
}

func writeError(w http.ResponseWriter, status int, message string) {
	writeJSON(w, status, map[string]string{"error": message})
}

func writeFields(w http.ResponseWriter, fields map[string]string) {
	writeJSON(w, http.StatusUnprocessableEntity, map[string]any{"errors": fields})
}

func writeStoreError(w http.ResponseWriter, err error) {
	if errors.Is(err, ErrNotFound) {
		writeError(w, http.StatusNotFound, "not found")
		return
	}
	log.Printf("error: %v", err)
	writeError(w, http.StatusInternalServerError, "internal error")
}
