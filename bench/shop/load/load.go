// Mixed-workload load generator for the shop implementations (examples/shop in Tern,
// bench/shop/rust, bench/shop/go): `load BASE_URL USERS CONNS SECONDS`.
// Setup (not timed): signs up USERS accounts and logs each in. Then CONNS keep-alive
// connections loop for SECONDS over: 60% GET /api/products/{random id}, 20% GET
// /api/products?page={1..50}, 10% POST /api/orders, 9.5% GET /api/orders, 0.5% POST /api/login
// (each login is ~20 ms of Argon2: at 20K req/s, 0.5% keeps 4 hashing threads under capacity).
// Prints "ready" when the setup is done, then requests/s, the p50/p99/p999 latency overall
// and p99 per kind, and non-2xx counts.
package main

import (
	"bytes"
	"encoding/json"
	"fmt"
	"io"
	"math/rand"
	"net/http"
	"os"
	"sort"
	"strconv"
	"sync"
	"time"
)

type user struct{ email, token string }

func main() {
	base := os.Args[1]
	nusers, _ := strconv.Atoi(os.Args[2])
	conns, _ := strconv.Atoi(os.Args[3])
	secs, _ := strconv.Atoi(os.Args[4])
	rate := 0 // > 0: open loop at this many requests/s (latency from the scheduled time)
	if len(os.Args) > 5 {
		rate, _ = strconv.Atoi(os.Args[5])
	}
	tr := &http.Transport{MaxIdleConnsPerHost: conns + 16, MaxConnsPerHost: conns + 16}
	cl := &http.Client{Transport: tr, Timeout: 30 * time.Second}
	run := fmt.Sprint(time.Now().UnixNano())
	users := make([]user, nusers)
	var wg sync.WaitGroup
	sem := make(chan bool, 32)
	for i := range users {
		wg.Add(1)
		sem <- true
		go func(i int) {
			defer wg.Done()
			defer func() { <-sem }()
			email := fmt.Sprintf("load-%s-%d@example.com", run, i)
			body := fmt.Sprintf(`{"email":%q,"name":"Load %d","password":"password-%d"}`, email, i, i)
			r, err := cl.Post(base+"/api/signup", "application/json", bytes.NewBufferString(body))
			if err != nil || r.StatusCode != 201 {
				panic(fmt.Sprint("signup failed ", err))
			}
			io.Copy(io.Discard, r.Body)
			r.Body.Close()
			r, err = cl.Post(base+"/api/login", "application/json", bytes.NewBufferString(fmt.Sprintf(`{"email":%q,"password":"password-%d"}`, email, i)))
			if err != nil || r.StatusCode != 200 {
				panic(fmt.Sprint("login failed ", err))
			}
			var t struct{ Token string }
			json.NewDecoder(r.Body).Decode(&t)
			r.Body.Close()
			users[i] = user{email, t.Token}
		}(i)
	}
	wg.Wait()
	fmt.Println("ready")
	os.Stdout.Sync()
	kinds := []string{"product", "page", "order", "orders", "login"}
	type sample struct {
		kind int
		d    time.Duration
	}
	var mu sync.Mutex
	var all []sample
	bad := map[string]int{}
	deadline := time.Now().Add(time.Duration(secs) * time.Second)
	var tickets chan time.Time
	if rate > 0 {
		tickets = make(chan time.Time, 1<<20)
		go func() {
			start := time.Now()
			for i := 0; ; i++ {
				at := start.Add(time.Duration(float64(i) * float64(time.Second) / float64(rate)))
				if at.After(deadline) {
					close(tickets)
					return
				}
				if d := time.Until(at); d > 0 {
					time.Sleep(d)
				}
				tickets <- at
			}
		}()
	}
	for c := 0; c < conns; c++ {
		wg.Add(1)
		go func(seed int64) {
			defer wg.Done()
			rng := rand.New(rand.NewSource(seed))
			var mine []sample
			mybad := map[string]int{}
			for time.Now().Before(deadline) {
				sched := time.Time{}
				if tickets != nil {
					t, ok := <-tickets
					if !ok {
						break
					}
					sched = t
				}
				x := rng.Intn(1000)
				u := users[rng.Intn(len(users))]
				var req *http.Request
				kind := 0
				switch {
				case x < 600:
					req, _ = http.NewRequest("GET", fmt.Sprintf("%s/api/products/%d", base, 1+rng.Intn(1000)), nil)
				case x < 800:
					kind = 1
					req, _ = http.NewRequest("GET", fmt.Sprintf("%s/api/products?page=%d", base, 1+rng.Intn(50)), nil)
				case x < 900:
					kind = 2
					req, _ = http.NewRequest("POST", base+"/api/orders", bytes.NewBufferString(fmt.Sprintf(`{"product_id":%d,"qty":%d}`, 1+rng.Intn(1000), 1+rng.Intn(3))))
					req.Header.Set("Authorization", "Bearer "+u.token)
				case x < 995:
					kind = 3
					req, _ = http.NewRequest("GET", base+"/api/orders", nil)
					req.Header.Set("Authorization", "Bearer "+u.token)
				default:
					kind = 4
					req, _ = http.NewRequest("POST", base+"/api/login", bytes.NewBufferString(fmt.Sprintf(`{"email":%q,"password":%q}`, u.email, passwordOf(u.email))))
				}
				req.Header.Set("Content-Type", "application/json")
				t := time.Now()
				if !sched.IsZero() {
					t = sched // open loop: time from when the request was due
				}
				r, err := cl.Do(req)
				if err != nil {
					mybad["error"]++
					continue
				}
				io.Copy(io.Discard, r.Body)
				r.Body.Close()
				d := time.Since(t)
				if r.StatusCode >= 300 {
					mybad[kinds[kind]+" "+strconv.Itoa(r.StatusCode)]++
				}
				mine = append(mine, sample{kind, d})
			}
			mu.Lock()
			all = append(all, mine...)
			for k, v := range mybad {
				bad[k] += v
			}
			mu.Unlock()
		}(int64(c))
	}
	wg.Wait()
	pct := func(ds []time.Duration, p float64) float64 {
		if len(ds) == 0 {
			return 0
		}
		sort.Slice(ds, func(a, b int) bool { return ds[a] < ds[b] })
		return float64(ds[int(float64(len(ds)-1)*p)].Microseconds()) / 1000
	}
	var ds []time.Duration
	per := make([][]time.Duration, len(kinds))
	for _, s := range all {
		ds = append(ds, s.d)
		per[s.kind] = append(per[s.kind], s.d)
	}
	fmt.Printf("rps %d\np50_ms %.2f\np99_ms %.2f\np999_ms %.2f\n", len(all)/secs, pct(ds, 0.5), pct(ds, 0.99), pct(ds, 0.999))
	for i, k := range kinds {
		fmt.Printf("%s_p99_ms %.2f\n", k, pct(per[i], 0.99))
	}
	for k, v := range bad {
		fmt.Printf("non2xx[%s] %d\n", k, v)
	}
}

// the password load-<run>-<i>@example.com was given at signup: password-<i>
func passwordOf(email string) string {
	at := len(email) - len("@example.com")
	j := at
	for j > 0 && email[j-1] != '-' {
		j--
	}
	return "password-" + email[j:at]
}
