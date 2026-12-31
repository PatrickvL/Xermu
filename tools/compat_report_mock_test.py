#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
"""A compatibility report sent to a local mock of EmuReady's API
(doc/design/compat-reports.md): `test_frontend --report-mock <url>` looks up
the performance scales and posts pcListings.create to 127.0.0.1; this
checks what arrived: the method and path, the User-Agent, the token only in
the Authorization header of the POST (never in a URL or a lookup), and the
body's fields.  Nothing goes to a real service.
Skipped (77) without curl.
usage: compat_report_mock_test.py <test_frontend>
"""
import http.server
import json
import shutil
import subprocess
import sys
import threading

SCALES = {'result': {'data': {'json': [{'id': 53, 'label': 'Ingame', 'rank': 5}]}}}
CREATED = {'result': {'data': {'json': {'id': 'r-mock', 'status': 'PENDING'}}}}
seen = []


class Mock(http.server.BaseHTTPRequestHandler):
    def answer(self, obj, code=200):
        data = json.dumps(obj).encode()
        self.send_response(code)
        self.send_header('Content-Type', 'application/json')
        self.send_header('Content-Length', str(len(data)))
        self.end_headers()
        self.wfile.write(data)

    def do_GET(self):
        seen.append(('GET', self.path, dict(self.headers), b''))
        if self.path == '/api/mobile/trpc/general.performanceScales':
            self.answer(SCALES)
        else:
            self.answer({'error': {'json': {'message': 'not found'}}}, 404)

    def do_POST(self):
        body = self.rfile.read(int(self.headers.get('Content-Length', 0)))
        seen.append(('POST', self.path, dict(self.headers), body))
        self.answer(CREATED)

    def log_message(self, *args):
        pass


def main():
    if not shutil.which('curl'):
        print('SKIP: no curl')
        return 77
    server = http.server.HTTPServer(('127.0.0.1', 0), Mock)
    threading.Thread(target=server.serve_forever, daemon=True).start()
    base = f'http://127.0.0.1:{server.server_address[1]}/api/mobile/trpc'
    r = subprocess.run([sys.argv[1], '--report-mock', base], capture_output=True, text=True, timeout=60)
    server.shutdown()
    print(r.stdout.strip())
    errors = []
    if r.returncode != 0 or 'created r-mock' not in r.stdout:
        errors.append(f'exit {r.returncode}: {r.stdout!r} {r.stderr!r}')
    if [s[:2] for s in seen] != [('GET', '/api/mobile/trpc/general.performanceScales'),
                                 ('POST', '/api/mobile/trpc/pcListings.create')]:
        errors.append(f'requests {[s[:2] for s in seen]}')
    for method, path, headers, _ in seen:
        if not headers.get('User-Agent', '').startswith('Xermu/'):
            errors.append(f'{method}: User-Agent {headers.get("User-Agent")!r}')
        if 'mock-token' in path or 'mock-key' in path:
            errors.append(f'{method}: a secret in the URL')
        auth = headers.get('Authorization')
        if method == 'GET' and auth:
            errors.append('GET: an Authorization header')
        if method == 'POST':
            if auth != 'Bearer mock-token':
                errors.append(f'POST: Authorization {auth!r}')
            if headers.get('x-api-key') != 'mock-key' or headers.get('Content-Type') != 'application/json':
                errors.append('POST: x-api-key or Content-Type')
    if len(seen) == 2:
        try:
            j = json.loads(seen[1][3])['json']
            want = {'gameId': 'g1', 'emulatorId': 'e1', 'cpuId': 'c1', 'gpuId': 'p1', 'performanceId': 53,
                    'memorySize': 15, 'os': 'LINUX', 'osVersion': '6.1.0'}
            for k, v in want.items():
                if j.get(k) != v:
                    errors.append(f'body {k} = {j.get(k)!r}, not {v!r}')
            if not j.get('notes', '').startswith('Training level;') or 'Reported from Xermu.' not in j['notes']:
                errors.append('body notes')
        except (ValueError, KeyError) as e:
            errors.append(f'body: {e}')
    for e in errors:
        print('FAIL:', e)
    if not errors:
        print('PASS: report sent to the local mock as expected')
    return 1 if errors else 0


if __name__ == '__main__':
    sys.exit(main())
