// TechEmpower-style app: JSON serialization, one random DB row, N random DB rows.
package main

import (
	"database/sql"
	"encoding/json"
	"math/rand/v2"
	"net/http"
	"runtime"
	"strconv"

	_ "github.com/mattn/go-sqlite3"
)

type Message struct {
	Message string `json:"message"`
}

type World struct {
	ID           int `json:"id"`
	RandomNumber int `json:"randomNumber"`
}

var stmt *sql.Stmt

func fetch(id int) World {
	var w World
	stmt.QueryRow(id).Scan(&w.ID, &w.RandomNumber)
	return w
}

func main() {
	db, err := sql.Open("sqlite3", "file:world.db?_journal_mode=WAL")
	if err != nil {
		panic(err)
	}
	db.SetMaxOpenConns(runtime.GOMAXPROCS(0) * 2)
	db.SetMaxIdleConns(runtime.GOMAXPROCS(0) * 2)
	stmt, err = db.Prepare("SELECT id, randomNumber FROM world WHERE id = ?")
	if err != nil {
		panic(err)
	}
	http.HandleFunc("/json", func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "application/json")
		json.NewEncoder(w).Encode(Message{"Hello, World!"})
	})
	http.HandleFunc("/db", func(w http.ResponseWriter, r *http.Request) {
		w.Header().Set("Content-Type", "application/json")
		json.NewEncoder(w).Encode(fetch(rand.IntN(10000) + 1))
	})
	http.HandleFunc("/queries", func(w http.ResponseWriter, r *http.Request) {
		n, _ := strconv.Atoi(r.URL.Query().Get("n"))
		n = max(1, min(500, n))
		worlds := make([]World, n)
		for i := range worlds {
			worlds[i] = fetch(rand.IntN(10000) + 1)
		}
		w.Header().Set("Content-Type", "application/json")
		json.NewEncoder(w).Encode(worlds)
	})
	http.ListenAndServe(":8094", nil)
}
