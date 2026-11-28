"""Minimal deterministic GCS JSON API emulator for the QEMU integration test."""
import base64
import json
import subprocess
import tempfile
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import parse_qs, unquote, urlsplit


class Server(ThreadingHTTPServer):

    def __init__(self, public_key):
        super().__init__(('127.0.0.1', 18765), Handler)
        self.public_key = public_key
        self.objects = {}
        self.uploads = {}
        self.sequence = 0
        self.errors = []


class Handler(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'

    def log_message(self, *_args):
        pass

    def response(self, status, body=b'', headers=None):
        self.send_response(status)
        for (name, value) in (headers or {}).items():
            self.send_header(name, value)
        self.send_header('Content-Length', str(len(body)))
        self.end_headers()
        self.wfile.write(body)

    def json_response(self, status, value, headers=None):
        self.response(status, json.dumps(value, separators=(',', ':')).encode(), headers)

    def body(self):
        return self.rfile.read(int(self.headers.get('Content-Length', 0)))

    def metadata(self, key, obj):
        return {'name': key, 'generation': str(obj['generation']), 'size': str(len(obj['data'])), 'contentType': obj['type']}

    def authorized(self):
        if self.headers.get('Authorization') != 'Bearer test-token':
            self.server.errors.append('missing bearer token')
            self.response(401)
            return False
        return True

    def do_POST(self):
        path = urlsplit(self.path)
        body = self.body()
        if path.path == '/token':
            form = parse_qs(body.decode())
            assertion = form.get('assertion', [''])[0]
            parts = assertion.split('.')
            try:
                assert form['grant_type'] == ['urn:ietf:params:oauth:grant-type:jwt-bearer'] and len(parts) == 3
                decode = lambda x: base64.urlsafe_b64decode(x + '=' * (-len(x) % 4))
                (header, claims) = (json.loads(decode(parts[0])), json.loads(decode(parts[1])))
                assert header['alg'] == 'RS256' and claims['aud'] == 'https://oauth2.googleapis.com/token'
                assert claims['scope'] == 'https://www.googleapis.com/auth/devstorage.read_write'
                with tempfile.TemporaryDirectory() as directory:
                    from pathlib import Path
                    d = Path(directory)
                    (d / 'sig').write_bytes(decode(parts[2]))
                    (d / 'input').write_bytes('.'.join(parts[:2]).encode())
                    subprocess.run(['openssl', 'dgst', '-sha256', '-verify', self.server.public_key, '-signature', str(d / 'sig'), str(d / 'input')], check=True, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
            except Exception as exc:
                self.server.errors.append('invalid assertion: ' + str(exc))
                self.response(400)
                return
            self.json_response(200, {'access_token': 'test-token', 'token_type': 'Bearer', 'expires_in': 3600})
            return
        if not self.authorized():
            return
        query = parse_qs(path.query)
        if path.path != '/upload/storage/v1/b/test-bucket/o' or query.get('uploadType') != ['resumable']:
            self.server.errors.append('bad upload initiation')
            self.response(400)
            return
        key = query.get('name', [''])[0]
        condition = query.get('ifGenerationMatch', [None])[0]
        self.server.sequence += 1
        ident = str(self.server.sequence)
        self.server.uploads[ident] = {'key': key, 'condition': condition, 'total': int(self.headers['X-Upload-Content-Length']), 'type': self.headers['X-Upload-Content-Type'], 'data': bytearray()}
        self.response(200, headers={'Location': f'https://storage.googleapis.com/upload/storage/v1/b/test-bucket/o?upload_id={ident}'})

    def do_PUT(self):
        path = urlsplit(self.path)
        query = parse_qs(path.query)
        body = self.body()
        if not self.authorized():
            return
        upload = self.server.uploads.get(query.get('upload_id', [''])[0])
        if upload is None:
            self.response(404)
            return
        begin = len(upload['data'])
        total = upload['total']
        expected = f'bytes {begin}-{begin + len(body) - 1}/{total}' if body else 'bytes */0'
        if self.headers.get('Content-Range') != expected:
            self.server.errors.append('invalid content range')
            self.response(400)
            return
        upload['data'].extend(body)
        if len(upload['data']) < total:
            self.response(308, headers={'Range': f"bytes=0-{len(upload['data']) - 1}"})
            return
        current = self.server.objects.get(upload['key'])
        condition = upload['condition']
        if condition == '0' and current is not None or (condition not in (None, '0') and (current is None or str(current['generation']) != condition)):
            self.response(412)
            return
        self.server.sequence += 1
        obj = {'data': bytes(upload['data']), 'type': upload['type'], 'generation': self.server.sequence}
        self.server.objects[upload['key']] = obj
        self.json_response(200, self.metadata(upload['key'], obj))

    def do_GET(self):
        path = urlsplit(self.path)
        query = parse_qs(path.query)
        if not self.authorized():
            return
        prefix = '/storage/v1/b/test-bucket/o'
        if path.path == prefix:
            key_prefix = query.get('prefix', [''])[0]
            limit = int(query.get('maxResults', ['128'])[0])
            token = query.get('pageToken', [''])[0]
            keys = sorted((k for k in self.server.objects if k.startswith(key_prefix) and k > token))
            page = keys[:limit]
            result = {'items': [self.metadata(k, self.server.objects[k]) for k in page]}
            if len(keys) > limit:
                result['nextPageToken'] = page[-1]
            self.json_response(200, result)
            return
        if not path.path.startswith(prefix + '/'):
            self.response(404)
            return
        key = unquote(path.path[len(prefix) + 1:])
        obj = self.server.objects.get(key)
        if obj is None:
            self.response(404)
            return
        if query.get('ifGenerationMatch', [str(obj['generation'])])[0] != str(obj['generation']):
            self.response(412)
            return
        if query.get('alt') == ['media']:
            try:
                (first, last) = self.headers['Range'][6:].split('-')
                data = obj['data'][int(first):int(last) + 1]
            except Exception:
                self.response(400)
                return
            self.response(206, data)
            return
        self.json_response(200, self.metadata(key, obj))

    def do_DELETE(self):
        path = urlsplit(self.path)
        query = parse_qs(path.query)
        if not self.authorized():
            return
        prefix = '/storage/v1/b/test-bucket/o/'
        if not path.path.startswith(prefix):
            self.response(404)
            return
        key = unquote(path.path[len(prefix):])
        obj = self.server.objects.get(key)
        if obj is None:
            self.response(404)
            return
        if query.get('ifGenerationMatch', [str(obj['generation'])])[0] != str(obj['generation']):
            self.response(412)
            return
        del self.server.objects[key]
        self.response(204)
