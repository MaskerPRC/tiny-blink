#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""Loopback test server for the engine's network E2E tests.

python tools/devserver.py [port]      (default 8765, binds 127.0.0.1 only)

Endpoints (besides static files from out_logs/, which keeps the old
self-test's mini.html working):
  /hdr                 JSON of every request header
  /page                minimal HTML page on this origin (scripts/XHR baseline)
  /utf8                UTF-8 text without a charset declaration
  /count-cache?k=name  hit counter per name, with Cache-Control: max-age=3600
  /cookie/set          Set-Cookie: sid=abc123; Path=/   -> "set"
  /cookie/echo         the Cookie request header ("" when none)
  /redirect?n=2        302 chain, ends at /target
  /target              plain text "target"
  /post                echoes the request body with its content type
  /gbk                 GBK-encoded HTML without a charset declaration
  /slow?ms=300         answers after ms milliseconds
  /chunk               chunked transfer-encoding body
  /cache               Cache-Control: max-age=3600
  /status?code=404     any status code
  /setcookie-then-html sets a cookie, then returns HTML that fetches /cookie/echo
Every request line is logged to stdout for the tests to grep.
"""
import json
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlparse, parse_qs

ROOT = __file__.rsplit('/', 1)[0] if '/' in __file__ else '.'
COUNTS = {}


class Handler(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'

    def log_message(self, fmt, *args):
        sys.stdout.write('%s %s\n' % (self.command, self.path))
        sys.stdout.flush()

    def _send(self, body, status=200, ctype='text/plain; charset=utf-8', extra=None):
        if isinstance(body, str):
            body = body.encode('utf-8')
        self.send_response(status)
        self.send_header('Content-Type', ctype)
        self.send_header('Content-Length', str(len(body)))
        if not getattr(self, 'plain', False):
            self.send_header('Access-Control-Allow-Origin', '*')
        self.plain = False
        for k, v in (extra or []):
            self.send_header(k, v)
        self.end_headers()
        self.wfile.write(body)

    def do_GET(self):
        u = urlparse(self.path)
        q = parse_qs(u.query)
        p = u.path
        if p == '/hdr':
            self._send(json.dumps(dict(self.headers.items())))
        elif p == '/page':
            self._send('<!DOCTYPE html><html><head><title>shell</title></head>'
                       '<body>shell</body></html>', ctype='text/html; charset=utf-8')
        elif p == '/no-cors':
            self.plain = True
            self._send('no cors headers here')
        elif p == '/utf8':
            self._send('caf\u00e9 \u4e2d\u6587', ctype='text/plain')
        elif p == '/count-cache':
            key = q.get('k', ['default'])[0]
            COUNTS[key] = COUNTS.get(key, 0) + 1
            self._send(str(COUNTS[key]), extra=[('Cache-Control', 'max-age=3600')])
        elif p == '/cookie/set':
            self._send('set', extra=[('Set-Cookie', 'sid=abc123; Path=/')])
        elif p == '/cookie/echo':
            self._send(self.headers.get('Cookie', ''))
        elif p == '/redirect':
            n = int(q.get('n', ['1'])[0])
            if n > 1:
                self._send('', 302, extra=[('Location', '/redirect?n=%d' % (n - 1))])
            else:
                self._send('', 302, extra=[('Location', '/target')])
        elif p == '/target':
            self._send('target')
        elif p == '/gbk':
            html = '<html><head><title>gbk</title></head><body><p id=t>中文测试</p></body></html>'
            self._send(html.encode('gbk'), ctype='text/html')
        elif p == '/slow':
            time.sleep(int(q.get('ms', ['300'])[0]) / 1000.0)
            self._send('slow')
        elif p == '/chunk':
            self.send_response(200)
            self.send_header('Content-Type', 'text/plain; charset=utf-8')
            self.send_header('Transfer-Encoding', 'chunked')
            self.send_header('Access-Control-Allow-Origin', '*')
            self.end_headers()
            for part in (b'alpha-', b'beta-', b'gamma'):
                self.wfile.write(('%x\r\n' % len(part)).encode() + part + b'\r\n')
                self.wfile.flush()
                time.sleep(0.05)
            self.wfile.write(b'0\r\n\r\n')
        elif p == '/cache':
            self._send('cached', extra=[('Cache-Control', 'max-age=3600')])
        elif p == '/status':
            code = int(q.get('code', ['404'])[0])
            self._send('status %d' % code, status=code)
        elif p == '/setcookie-then-html':
            html = ('<html><body><div id=o></div><script>'
                    'var x=new XMLHttpRequest();x.open("GET","/cookie/echo",false);x.send();'
                    'document.getElementById("o").textContent=x.responseText;'
                    'document.title="C:"+x.responseText;</script></body></html>')
            self._send(html, ctype='text/html; charset=utf-8',
                       extra=[('Set-Cookie', 'first=1; Path=/')])
        else:
            try:
                with open(ROOT + '/out_logs' + p, 'rb') as f:
                    data = f.read()
                ctype = 'text/html; charset=utf-8' if p.endswith('.html') else 'application/octet-stream'
                self._send(data, ctype=ctype)
            except IOError:
                self._send('not found', 404)

    def do_HEAD(self):
        self.do_GET()

    def do_POST(self):
        n = int(self.headers.get('Content-Length', '0') or 0)
        body = self.rfile.read(n) if n else b''
        p = urlparse(self.path).path
        if p == '/post':
            self._send(body, ctype=self.headers.get('Content-Type', 'text/plain'))
        else:
            self._send('post:' + body.decode('utf-8', 'replace'))


def main():
    port = int(sys.argv[1]) if len(sys.argv) > 1 else 8765
    srv = ThreadingHTTPServer(('127.0.0.1', port), Handler)
    sys.stdout.write('devserver on http://127.0.0.1:%d\n' % port)
    sys.stdout.flush()
    srv.serve_forever()


if __name__ == '__main__':
    main()
