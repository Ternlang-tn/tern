# Part of ternc, the Tern compiler. See compiler/__init__.py for the layout.
"""Standard-library functions implemented in C (owned by the stdlib workstream):
crypto (runtime/crypto.h), tls (runtime/tls.h), and the C side of time, log, os and fs
additions. Same format as types.STD_FNS: name -> (param types, result, C template), where
{0}, {1}... are the arguments and {line} the source line. types.py merges this table.

A program that uses module m gets `#define TERN_STD_<M> 1`, and the runtime headers for
optional modules are guarded by it, so a program that doesn't import them doesn't grow.
build_flags() says which extra C flags / libraries a set of modules needs on a target."""
import os

STDLIB_FNS = {
    # crypto: hashes, MACs, KDFs, randomness, encodings (runtime/crypto.h)
    'crypto.sha256': (['str'], 'str', 'tern_sha256_s({0})'),
    'crypto.sha512': (['str'], 'str', 'tern_sha512_s({0})'),
    'crypto.hmac_sha256': (['str', 'str'], 'str', 'tern_hmac_sha256_s({0}, {1})'),
    'crypto.hmac_sha512': (['str', 'str'], 'str', 'tern_hmac_sha512_s({0}, {1})'),
    'crypto.pbkdf2_sha256': (['str', 'str', 'int', 'int'], 'str', 'tern_pbkdf2_sha256_s({0}, {1}, {2}, {3}, {line})'),
    'crypto.argon2id': (['str', 'str', 'int', 'int', 'int', 'int'], 'str',
                        'tern_argon2id_s({0}, {1}, {2}, {3}, {4}, {5}, {line})'),
    'crypto.hash_password': (['str'], 'str', 'tern_hash_password({0})'),
    'crypto.verify_password': (['str', 'str'], 'bool', 'tern_verify_password({0}, {1})'),
    'crypto.random_bytes': (['int'], 'str', 'tern_random_bytes_s({0}, {line})'),
    'crypto.random_int': (['int', 'int'], 'int', 'tern_crypto_rand_int({0}, {1}, {line})'),
    'crypto.equal': (['str', 'str'], 'bool', 'tern_ct_equal({0}, {1})'),
    'crypto.hex': (['str'], 'str', 'tern_hex_encode({0})'),
    'crypto.unhex': (['str'], 'str', 'tern_hex_decode({0})'),
    'crypto.base64': (['str'], 'str', 'tern_b64_encode({0}, false)'),
    'crypto.base64url': (['str'], 'str', 'tern_b64_encode({0}, true)'),
    'crypto.base64_decode': (['str'], 'str', 'tern_b64_decode({0}, false)'),
    'crypto.base64url_decode': (['str'], 'str', 'tern_b64_decode({0}, true)'),
    'crypto.uuid4': ([], 'str', 'tern_uuid4()'),
    'crypto.uuid7': ([], 'str', 'tern_uuid7()'),
    'crypto.error': ([], 'str', 'tern_crypto_error()'),

    # tls: TLS on net.Conn sockets (runtime/tls.h; the public functions are in std/tls.tn)
    'tls._client': (['int', 'str', 'bool', 'int'], 'bool', 'tern_tls_client({0}, {1}, {2}, {3})'),
    'tls._server_ctx': (['str', 'str'], 'int', 'tern_tls_server_ctx({0}, {1}, {line})'),
    'tls._accept': (['int', 'int', 'int'], 'bool', 'tern_tls_accept({0}, {1}, {2})'),
    'tls._version': (['int'], 'str', 'tern_tls_version({0})'),
    'tls.trust': (['str'], 'bool', 'tern_tls_trust({0})'),
    # pg: PostgreSQL (runtime/pg.h; the API is std/pg.tn)
    'pg._connect': (['str'], 'int', 'tern_pg_connect({0})'),
    'pg._close': (['int'], 'void', 'tern_pg_close({0})'),
    'pg._broken': (['int'], 'bool', 'tern_pg_broken({0})'),
    'pg._in_tx': (['int'], 'bool', 'tern_pg_in_tx({0})'),
    'pg._exec': (['int', 'str', '[str]'], 'int', 'tern_pg_exec({0}, {1}, (StrArr_t*){2})'),
    'pg._query': (['int', 'str', '[str]', 'int'], 'str', 'tern_pg_query({0}, {1}, (StrArr_t*){2}, {3})'),
    'pg._pool_new': ([], 'int', 'tern_pg_pool_new()'),
    'pg._bound': (['int'], 'int', 'tern_pg_bound({0})'),
    'pg._bind': (['int', 'int'], 'void', 'tern_pg_bind({0}, {1})'),
    'pg._unbind': (['int'], 'void', 'tern_pg_unbind({0})'),
    'pg.error': ([], 'str', 'tern_pg_error()'),
    # time: formatting, parsing, calendar fields, durations, the monotonic clock (runtime/clock.h)
    'time.mono_ns': ([], 'int', 'tern_mono_now_ns()'),
    'time.mono_ms': ([], 'int', '(tern_mono_now_ns() / 1000000)'),
    'time.format': (['float', 'str'], 'str', 'tern_time_format({0}, {1}, false)'),
    'time.format_local': (['float', 'str'], 'str', 'tern_time_format({0}, {1}, true)'),
    'time.rfc3339': (['float'], 'str', 'tern_time_rfc3339({0}, false)'),
    'time.rfc3339_local': (['float'], 'str', 'tern_time_rfc3339({0}, true)'),
    'time.parse_rfc3339': (['str'], 'float', 'tern_time_parse_rfc3339({0})'),
    'time.parse': (['str', 'str'], 'float', 'tern_time_parse({0}, {1}, false)'),
    'time.parse_local': (['str', 'str'], 'float', 'tern_time_parse({0}, {1}, true)'),
    'time.offset': (['float'], 'int', 'tern_time_offset({0})'),
    'time.date': (['int', 'int', 'int', 'int', 'int', 'int'], 'float', 'tern_time_date({0}, {1}, {2}, {3}, {4}, {5})'),
    'time._fields': (['float', 'bool'], 'time.Date',
                     '({{ tern_date _d = tern_time_fields({0}, {1}); (Stime__Date_t){{ .year = _d.year, .month = _d.month, '
                     '.day = _d.day, .hour = _d.hour, .minute = _d.minute, .second = _d.second, .nano = _d.nano, '
                     '.weekday = _d.weekday, .yday = _d.yday, .offset = _d.offset }}; }})'),
    'time.duration': (['float'], 'str', 'tern_duration_str({0})'),
    'time.parse_duration': (['str'], 'float', 'tern_duration_parse({0})'),
    'time.error': ([], 'str', 'tern_time_error()'),
    # log: leveled, structured logging to stderr (runtime/clock.h)
    'log._enabled': (['int'], 'bool', 'tern_log_enabled({0})'),
    'log._write': (['int', 'str', '[str]'], 'void', 'tern_log_write({0}, {1}, (StrArr_t*){2})'),
    'log.set_level': (['str'], 'bool', 'tern_log_set_level({0})'),
    'log.set_format': (['str'], 'bool', 'tern_log_set_format({0})'),
    # os: signals (runtime/std.h)
    'os.wait_signal': ([], 'str', 'tern_os_wait_signal()'),
    'os.eprint': (['str'], 'void', 'tern_os_eprint({0})'),
    'os.run_input': (['str', '[str]', 'str'], 'os.Output',
                     '({{ tern_proc _p = tern_os_run({0}, (StrArr_t*){1}, {2}); (Sos__Output_t){{ .status = _p.status, '
                     '.out = tern_enc(_p.out), .err = tern_enc(_p.err) }}; }})'),
    'os.read_line': ([], 'str', 'tern_os_read_line()'),
    'os.read_all': ([], 'str', 'tern_os_read_all()'),
    # fs additions (runtime/std.h)
    'fs.error': ([], 'str', 'tern_fs_error()'),
    'fs.rename': (['str', 'str'], 'bool', 'tern_fs_rename({0}, {1})'),
    'fs.stat': (['str'], 'fs.Info',
                '({{ tern_fs_info _i = tern_fs_stat({0}); (Sfs__Info_t){{ .exists = _i.exists, .is_dir = _i.is_dir, '
                '.size = _i.size, .modified = _i.modified }}; }})'),
    'fs._open': (['str', 'int'], 'int', 'tern_fs_open({0}, {1})'),
    'fs._read_line': (['int'], 'str', 'tern_file_read_line({0}, {line})'),
    'fs._read': (['int', 'int'], 'str', 'tern_file_read({0}, {1}, {line})'),
    'fs._write': (['int', 'str'], 'bool', 'tern_file_write({0}, {1}, {line})'),
    'fs._close': (['int'], 'bool', 'tern_file_close({0})'),
    'web._find_from': (['str', 'str', 'int'], 'int', 'web_find_from({0}, {1}, {2})'),
    'web._route_stream': (['int'], 'void', 'web_route_stream({0}, {line})'),
    'web._server_limit': (['int', 'int'], 'void', 'web_server_limit({0}, {1}, {line})'),
    'web._body_read': (['int'], 'str', 'web_body_read({0}, {line})'),
    'web._body_save': (['str', 'bool'], 'int', 'web_body_save({0}, {1}, {line})'),
    'web._part_next': ([], 'web.Part',
                       '({{ web_part _p = web_part_next({line}); (Sweb__Part_t){{ .name = tern_enc(_p.name), '
                       '.filename = tern_enc(_p.filename), .content_type = tern_enc(_p.ct), .data = tern_enc(TERN_EMPTY_STR) }}; }})'),
    'web._part_read': (['int'], 'str', 'web_part_read({0}, {line})'),
    # web: static files (runtime/web.h)
    'web._static': (['str', 'str', 'str'], 'web.Response',
                    '({{ web_sres _s = web_static({0}, {1}, {2}); (Sweb__Response_t){{ .status = _s.status, '
                    '.content_type = tern_enc(_s.ct), .body = tern_enc(_s.body), .headers = tern_enc(_s.headers), .upgrade = _s.up }}; }})'),
    # web: HTTPS serving (runtime/web.h; a runtime error without `import tls`)
    'web._server_listen_tls': (['int', 'str', 'int', 'fn(web.Request)web.Response', 'str', 'str'], 'int',
                               'web_server_listen_tls({0}, {1}, {2}, {3}, {4}, {5}, {line})'),
}


def openssl_prefix():
    for p in (os.environ.get('TERN_OPENSSL'), '/opt/homebrew/opt/openssl@3', '/usr/local/opt/openssl@3'):
        if p and os.path.exists(os.path.join(p, 'include', 'openssl', 'ssl.h')):
            return p
    return None


def build_flags(mods, target):
    """(extra cflags, extra linker flags) for the std modules a program uses on a target."""
    cflags, ldflags = [], []
    if 'tls' in mods and not target.startswith('wasm'):
        p = openssl_prefix() if target == 'native' else None
        if target == 'macos-x86_64':           # Intel Homebrew's OpenSSL (Apple silicon's is arm64-only)
            p = '/usr/local/opt/openssl@3' if os.path.exists('/usr/local/opt/openssl@3/lib/libssl.a') else None
        if p and os.environ.get('TERN_OPENSSL_DYNAMIC') == '1':
            cflags.append(f"-I{p}/include")        # smaller, but needs that OpenSSL where it runs
            ldflags += [f"-L{p}/lib", '-lssl', '-lcrypto']
        elif p:
            # static: the executable stays self-contained (no libssl.dylib needed where it runs)
            cflags.append(f"-I{p}/include")
            ldflags += [f"{p}/lib/libssl.a", f"{p}/lib/libcrypto.a", '-Wl,-dead_strip']   # (-600 KB)
        else:
            ldflags += ['-lssl', '-lcrypto']
    return cflags, ldflags
