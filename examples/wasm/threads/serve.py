#!/usr/bin/env python3
"""Serves this directory with the headers browsers require for SharedArrayBuffer
(cross-origin isolation), which threaded wasm needs: python3 serve.py [port]"""
import http.server
import sys


class Handler(http.server.SimpleHTTPRequestHandler):
    def end_headers(self):
        self.send_header('Cross-Origin-Opener-Policy', 'same-origin')
        self.send_header('Cross-Origin-Embedder-Policy', 'require-corp')
        super().end_headers()


http.server.ThreadingHTTPServer.allow_reuse_address = True
port = int(sys.argv[1]) if len(sys.argv) > 1 else 8766
print(f"http://localhost:{port}/")
http.server.ThreadingHTTPServer(('', port), Handler).serve_forever()
