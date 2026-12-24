#!/bin/sh
# Runs the built server in the foreground. Settings: PORT, DB_PATH, APP_SECRET.
set -eu
# Not cd: a relative DB_PATH is relative to the caller's directory.
exec "$(dirname "$0")/bin/server"
