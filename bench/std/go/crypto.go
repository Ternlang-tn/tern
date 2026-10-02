package main

import (
	"crypto/hmac"
	"crypto/pbkdf2"
	"crypto/sha256"
	"crypto/sha512"
	"encoding/hex"
	"fmt"
	"golang.org/x/crypto/chacha20poly1305"
	"strings"
	"time"

	"golang.org/x/crypto/argon2"
)

func main() {
	big := []byte(strings.Repeat("abcdefgh", 8*1024*1024))
	t := time.Now()
	var d [32]byte
	for i := 0; i < 4; i++ {
		d = sha256.Sum256(big)
	}
	dt := time.Since(t).Seconds()
	fmt.Printf("sha256_MBps %d %s\n", int(256/dt), hex.EncodeToString(d[:])[:8])
	t = time.Now()
	var d5 [64]byte
	for i := 0; i < 4; i++ {
		d5 = sha512.Sum512(big)
	}
	dt = time.Since(t).Seconds()
	fmt.Printf("sha512_MBps %d %s\n", int(256/dt), hex.EncodeToString(d5[:])[:8])

	msg := []byte(strings.Repeat("x", 64))
	key := []byte(strings.Repeat("k", 32))
	t = time.Now()
	acc := 0
	for i := 0; i < 1000000; i++ {
		m := hmac.New(sha256.New, key)
		m.Write(msg)
		acc += int(m.Sum(nil)[i%32])
	}
	fmt.Printf("hmac64_ns %d %d\n", int(time.Since(t).Seconds()*1000), acc)

	t = time.Now()
	var h []byte
	for i := 0; i < 20; i++ {
		h = argon2.IDKey([]byte("password"), []byte("somesalt12345678"), 2, 19456, 1, 32)
	}
	fmt.Printf("argon2id_ms %d %s\n", int(time.Since(t).Seconds()*1000/20*10), hex.EncodeToString(h)[:8])

	t = time.Now()
	k, _ := pbkdf2.Key(sha256.New, "password", []byte("somesalt"), 600000, 32)
	fmt.Printf("pbkdf2_600k_ms %d %s\n", int(time.Since(t).Seconds()*1000*10), hex.EncodeToString(k)[:8])

	aead, _ := chacha20poly1305.New([]byte(strings.Repeat("k", 32)))
	nonce := []byte(strings.Repeat("n", 12))
	mib := []byte(strings.Repeat("abcdefgh", 131072))
	t = time.Now()
	var sealed []byte
	for i := 0; i < 64; i++ {
		sealed = aead.Seal(sealed[:0], nonce, mib, nil)
	}
	fmt.Printf("chacha20poly1305_MBps %d %s\n", int(64/time.Since(t).Seconds()), hex.EncodeToString(sealed[len(sealed)-16:])[:8])
}
