#!/bin/sh
# Python (ctypes) loading a Tern shared library.
set -e
dir=$(mktemp -d)
"${TERN:-../../bin/tern}" build --shared ../../examples/embed/lib.tn -o "$dir/libstats.so"
python3 - "$dir/libstats.so" <<'PY'
import ctypes, sys
lib = ctypes.CDLL(sys.argv[1])
lib.sum_csv.restype, lib.sum_csv.argtypes = ctypes.c_int64, [ctypes.c_char_p]
lib.describe.restype, lib.describe.argtypes = ctypes.c_void_p, [ctypes.c_char_p]
lib.nth.restype, lib.nth.argtypes = ctypes.c_int64, [ctypes.c_char_p, ctypes.c_int64]
lib.tern_last_error.restype = ctypes.c_char_p
print("sum_csv:", lib.sum_csv(b"1, 2, 3, 4"))
p = lib.describe("ünïcode is fine: 7,8".split(":")[1].encode())
print("describe:", ctypes.string_at(p).decode())
lib.tern_free(ctypes.c_void_p(p))
print("nth:", lib.nth(b"1", 5), lib.tern_last_error().decode())
print("after error:", lib.nth(b"1,2", 1), lib.tern_last_error())
PY
rm -rf "$dir"
