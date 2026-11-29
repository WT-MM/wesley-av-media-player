"""A deliberately misbehaving HTTP file server for WAMKit's network tests.

Serves one directory on 127.0.0.1. The first path segment picks a behaviour:
  /range/F       correct Range support (206, Content-Range, ETag)
  /norange/F     ignores Range and sends the whole file with 200
  /slow/F        correct, but every response waits 0.4 s first
  /stall/F       correct, but waits 30 s before answering
  /truncated/F   promises the range, sends half of it, closes
  /changing/F    the ETag changes after the first two requests
  /badrange/F    Content-Range that contradicts the request
  /redirect/F    302 to /range/F on the same origin
  /cross/F       302 to /range/F on the partner server (another origin)
  /loop/F        302 to itself, forever
  /ftp/F         302 to an ftp:// URL
  /status/N      responds with HTTP status N
Every request's Authorization header (or None) is recorded per path.
"""
import http.server
import ssl
import pathlib
import re
import threading
import time


class Server(http.server.ThreadingHTTPServer):
    daemon_threads = True

    def __init__(self, root, tls=None):
        super().__init__(('127.0.0.1', 0), Handler)
        self.scheme = 'http'
        if tls:
            context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
            context.load_cert_chain(*map(str, tls))
            self.socket = context.wrap_socket(self.socket, server_side=True)
            self.scheme = 'https'
        self.root = pathlib.Path(root)
        self.partner = None
        self.lock = threading.Lock()
        self.counts = {}
        self.authorization = []
        self.api_keys = []

    @property
    def base(self):
        return f'{self.scheme}://127.0.0.1:{self.server_address[1]}'

    def handle_error(self, request, client_address):
        pass  # refused handshakes and cancelled transfers are the point

    def start(self):
        threading.Thread(target=self.serve_forever, daemon=True).start()
        return self


class Handler(http.server.BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'

    def log_message(self, *args):
        pass

    def redirect(self, location):
        self.send_response(302)
        self.send_header('Location', location)
        self.send_header('Content-Length', '0')
        self.end_headers()

    def do_GET(self):
        server = self.server
        parts = self.path.split('?', 1)[0].split('/', 2)  # a query never names the file
        mode = parts[1] if len(parts) > 1 else ''
        name = parts[2] if len(parts) > 2 else ''
        with server.lock:
            server.authorization.append((self.path, self.headers.get('Authorization')))
            server.api_keys.append((self.path, self.headers.get('X-Api-Key')))
            count = server.counts.get(self.path, 0) + 1
            server.counts[self.path] = count
        try:
            self.respond(server, mode, name, count)
        except (BrokenPipeError, ConnectionResetError):
            pass

    def respond(self, server, mode, name, count):
        if mode == 'status':
            self.send_response(int(name))
            self.send_header('Content-Length', '0')
            self.end_headers()
            return
        if mode == 'redirect':
            return self.redirect(f'/range/{name}')
        if mode == 'cross':
            return self.redirect(f'{server.partner.base}/range/{name}')
        if mode == 'loop':
            return self.redirect(self.path)
        if mode == 'ftp':
            return self.redirect(f'ftp://127.0.0.1/{name}')
        path = (server.root / name).resolve()
        if not path.is_file() or server.root.resolve() not in path.parents:
            self.send_response(404)
            self.send_header('Content-Length', '0')
            self.end_headers()
            return
        data = path.read_bytes()
        if mode == 'norange':
            self.send_response(200)
            self.send_header('Content-Length', str(len(data)))
            self.end_headers()
            self.wfile.write(data)
            return
        match = re.fullmatch(r'bytes=(\d+)-(\d*)', self.headers.get('Range', ''))
        if not match or int(match.group(1)) >= len(data):
            self.send_response(416)
            self.send_header('Content-Range', f'bytes */{len(data)}')
            self.send_header('Content-Length', '0')
            self.end_headers()
            return
        first = int(match.group(1))
        last = min(int(match.group(2) or len(data) - 1), len(data) - 1)
        if mode == 'slow':
            time.sleep(0.4)
        if mode == 'stall':
            time.sleep(30)
        body = data[first:last + 1]
        etag = '"v2"' if mode == 'changing' and count > 2 else '"v1"'
        self.send_response(206)
        claimed = f'bytes {first}-{last}/{len(data)}'
        if mode == 'badrange':
            claimed = f'bytes {first + 1}-{last}/{len(data)}'
        self.send_header('Content-Range', claimed)
        self.send_header('Content-Length', str(len(body)))
        self.send_header('Accept-Ranges', 'bytes')
        self.send_header('ETag', etag)
        self.send_header('Last-Modified', 'Mon, 01 Jan 2024 00:00:00 GMT')
        self.end_headers()
        if mode == 'truncated':
            self.wfile.write(body[:len(body) // 2])
            self.wfile.flush()
            self.close_connection = True
            return
        self.wfile.write(body)


def start_pair(root):
    """Two servers on different ports: two origins over the same files."""
    first, second = Server(root).start(), Server(root).start()
    first.partner, second.partner = second, first
    return first, second
