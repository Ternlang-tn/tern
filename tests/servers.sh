#!/usr/bin/env bash
# The servers some tests look for, on a CI machine (they are skipped where there are none):
# PostgreSQL on 55432 (user postgres, password tern, TLS with the test certificate), Redis on
# 56379 and, over TLS, on 56381. Data goes to a temporary directory.
set -euo pipefail
cd "$(dirname "$0")/.."
d="${RUNNER_TEMP:-$(mktemp -d)}"; cert="$PWD/tests/run/std_tls"
case "$(uname -s)" in
    Darwin)
        brew install --quiet postgresql@16 redis > /dev/null
        pg="$(brew --prefix postgresql@16)/bin" ;;
    Linux)
        sudo apt-get -qq update && sudo DEBIAN_FRONTEND=noninteractive apt-get -qq install -y postgresql redis-server > /dev/null
        pg="$(ls -d /usr/lib/postgresql/*/bin | tail -1)" ;;
    *)                                            # Windows: PostgreSQL is on GitHub's machines; Redis' own source, built for it
        d="$(cygpath -m "$d")"; pg="$(cygpath -u "$PGBIN")"
        z="$(cygpath -u "$d")/redis.zip"
        curl -fsSL --retry 3 -o "$z" https://github.com/redis-windows/redis-windows/releases/download/8.12.2/Redis-8.12.2-Windows-x64-msys2.zip
        echo "885bbe7c561448d65b7330a74b173a215a9003ef6299eaf765d6e0f9f775c16a  $z" | sha256sum -c --quiet
        mkdir "$(cygpath -u "$d")/redis"
        "$(cygpath -u "$SYSTEMROOT")/System32/tar.exe" -xf "$d/redis.zip" -C "$d/redis"      # (Git's tar can't read zip files)
        PATH="$(dirname "$(find "$(cygpath -u "$d")/redis" -name redis-server.exe | head -1)"):$PATH" ;;
esac
echo tern > "$d/pw"
"$pg/initdb" -D "$d/pg" -U postgres -A scram-sha-256 --pwfile="$d/pw" -E UTF8 --locale=C > /dev/null
cp "$cert/cert.pem" "$d/pg/server.crt"; cp "$cert/key.pem" "$d/pg/server.key"; chmod 600 "$d/pg/server.key"
printf "port = 55432\nssl = on\nmax_connections = 200\n" >> "$d/pg/postgresql.conf"
[ "$(uname -s)" = Linux ] && echo "unix_socket_directories = '$d'" >> "$d/pg/postgresql.conf"
"$pg/pg_ctl" -D "$d/pg" -w -l "$d/pg/log" start || { cat "$d/pg/log"; exit 1; }

cp "$cert"/*.pem "$d/"; cd "$d"                   # (relative names: that Redis reads no C:/ paths)
redis-server --port 56379 --save "" --appendonly no > redis.log 2>&1 &
redis-server --port 0 --tls-port 56381 --tls-cert-file cert.pem --tls-key-file key.pem --tls-ca-cert-file ca.pem \
    --tls-auth-clients no --save "" --appendonly no > rediss.log 2>&1 &
for i in $(seq 50); do redis-cli -p 56379 ping 2> /dev/null | grep -q PONG && break; sleep 0.2; done
redis-cli -p 56379 ping || { cat redis.log; exit 1; }
redis-cli -p 56381 --tls --cacert ca.pem ping || { cat rediss.log; exit 1; }
