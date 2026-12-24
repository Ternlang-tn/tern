#!/bin/sh
# Runs the built server in the foreground. PORT, DB_PATH and APP_SECRET configure it.
# (The working directory is left alone, so a relative DB_PATH is relative to the caller's.)
exec "$(dirname "$0")/build/server"
