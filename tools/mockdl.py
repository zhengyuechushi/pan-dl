#!/usr/bin/env python3
"""A deliberately boring file server for the download tests.

It exists to produce the four situations the download engine has to survive and
that a real CDN only produces at random: a ranged resume (206), a server that
ignores Range (200), a chunked response with no Content-Length, and an expired
link (404). `--tls` wraps it so the same tests can prove the certificate path.

Usage:
    python3 tools/mockdl.py --port 9001
    python3 tools/mockdl.py --port 9443 --tls --cert c.pem --key k.pem
"""

import argparse
import hashlib
import ssl
import sys
import threading
import time
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
from urllib.parse import urlparse, parse_qs


def payload(size):
    """Deterministic bytes, so the test can rebuild them independently."""
    block = bytes((i * 31 + 7) & 0xFF for i in range(4096))
    out = bytearray()
    while len(out) < size:
        out.extend(block)
    return bytes(out[:size])


_BLOCK = bytes((i * 31 + 7) & 0xFF for i in range(4096))


def payload_at(start, length):
    """The same bytes as payload()[start:start+length], without building the
    whole file first. The pattern repeats every 4096 bytes, so any slice can be
    produced from the block itself - which is what lets a test serve a
    multi-hundred-megabyte file from a script that must not allocate it."""
    out = bytearray()
    pos = start
    while length > 0:
        off = pos % len(_BLOCK)
        n = min(len(_BLOCK) - off, length)
        out += _BLOCK[off:off + n]
        pos += n
        length -= n
    return bytes(out)


class Handler(BaseHTTPRequestHandler):
    protocol_version = 'HTTP/1.1'

    def log_message(self, fmt, *args):
        sys.stderr.write('%s %s\n' % (self.address_string(), fmt % args))

    def _params(self):
        parsed = urlparse(self.path)
        return parsed.path, parse_qs(parsed.query)

    def do_HEAD(self):
        self.do_GET(head_only=True)

    def do_GET(self, head_only=False):
        path, q = self._params()

        if path == '/missing':
            body = b'gone'
            self.send_response(404)
            self.send_header('Content-Length', str(len(body)))
            self.send_header('Connection', 'close')
            self.end_headers()
            if not head_only:
                self.wfile.write(body)
            return

        if path == '/redirect':
            self.send_response(302)
            self.send_header('Location', '/file?size=%s' % q.get('size', ['1000'])[0])
            self.send_header('Content-Length', '0')
            self.send_header('Connection', 'close')
            self.end_headers()
            return

        if path == '/echo':
            body = ('%s\n' % '\n'.join('%s: %s' % (k, v) for k, v in self.headers.items())).encode()
            self.send_response(200)
            self.send_header('Content-Type', 'text/plain')
            self.send_header('Content-Length', str(len(body)))
            self.send_header('Connection', 'close')
            self.end_headers()
            if not head_only:
                self.wfile.write(body)
            return

        # A stand-in for a quark CDN link: the bytes are public, the request is
        # not. Anything without the three headers a browser download carries is
        # answered 412 and stays unanswered - which is exactly the wall the
        # console hit, and the only way to test the fix off-hardware.
        # A signed link whose query was cut short. A real CDN recomputes the
        # signature over exactly what arrived, so a truncated URL is not a
        # shorter request but a rejected one - 412 on the apache front end,
        # 403 SignatureDoesNotMatch on the object-storage nodes. Fed by
        # /redirect-long and by the long direct link in test-stage2.sh.
        if path.startswith('/hotlink'):
            referer = self.headers.get('Referer', '')
            cookie = self.headers.get('Cookie', '')
            agent = self.headers.get('User-Agent', '')
            sig = q.get('sig', [''])[0]
            want = q.get('siglen', ['0'])[0]
            sys.stderr.write('HOTLINK path=%s sig=%d referer=%r cookie=%r ua=%r\n'
                             % (path, len(sig), referer, cookie[:60],
                                agent[:120]))
            sys.stderr.flush()
            if want.isdigit() and int(want) > 0 and len(sig) != int(want):
                body = ('{"status":412,"message":"signature truncated: got %d of %s"}'
                        % (len(sig), want)).encode()
                self.send_response(412)
                self.send_header('Content-Type', 'application/json')
                self.send_header('Content-Length', str(len(body)))
                self.send_header('Connection', 'close')
                self.end_headers()
                if not head_only:
                    self.wfile.write(body)
                return
            if (not referer.startswith('https://pan.quark.cn/')
                    or '__puus' not in cookie
                    or 'quark-cloud-drive' not in agent):
                body = b'{"status":412,"message":"hotlink denied"}'
                self.send_response(412)
                self.send_header('Content-Type', 'application/json')
                self.send_header('Content-Length', str(len(body)))
                self.send_header('Connection', 'close')
                self.end_headers()
                if not head_only:
                    self.wfile.write(body)
                return

        # A CDN that answers with a redirect to its storage node. The Location
        # is a signed URL of realistic length (~1.3 KB); at the old 512-byte
        # buffer the follow-up request carried half a signature.
        if path == '/redirect-long':
            target = ('/hotlink-r?size=%s&siglen=%s&sig=%s'
                      % (q.get('size', ['41000'])[0], q.get('siglen', ['1200'])[0],
                         'a' * int(q.get('siglen', ['1200'])[0])))
            self.send_response(302)
            self.send_header('Location', target)
            self.send_header('Content-Length', '0')
            self.send_header('Connection', 'close')
            self.end_headers()
            return

        # /nest/... serves the same bytes at any depth: a stand-in for a CDN
        # link whose path has directories in it, so the test can prove the saved
        # name is the last segment and not the whole path.
        if (path not in ('/file', '/slow', '/slowseg', '/chunked', '/hotlink',
                         '/hotlink-long', '/hotlink-r')
                and not path.startswith('/nest/')):
            self.send_response(404)
            self.send_header('Content-Length', '0')
            self.send_header('Connection', 'close')
            self.end_headers()
            return

        size = int(q.get('size', ['1048576'])[0])
        # /slowseg serves a few hundred megabytes; materialising that per
        # request would cost more memory than the machine running the test has,
        # so its bytes are generated slice by slice below.
        data = None if path == '/slowseg' else payload(size)
        start = 0
        end = size - 1
        rng = self.headers.get('Range')
        if rng and rng.startswith('bytes='):
            # Both ends, like a real CDN. Answering with "everything from start
            # to EOF" instead would hand one 32 MB range request the rest of a
            # multi-gigabyte file: the engine would write past the range it asked
            # for, its per-range completion count would never match, and a test
            # framed on "which ranges are complete" could never pass.
            first, _, last = rng.split('=', 1)[1].partition('-')
            try:
                start = int(first) if first.strip() else 0
                end = int(last) if last.strip() else size - 1
            except ValueError:
                start, end = 0, size - 1
            start = max(0, min(start, size))
            end = max(0, min(end, size - 1))
        if rng:
            # The resume test asserts on this line: it is the only proof that a
            # pre-seeded .part produced a ranged request rather than a restart.
            sys.stderr.write('RANGE %s %s\n' % (path, rng))
            sys.stderr.flush()
        if end < start:
            # A range starting past the end of the file: 416, as RFC 9110 says.
            self.send_response(416)
            self.send_header('Content-Range', 'bytes */%d' % size)
            self.send_header('Content-Length', '0')
            self.send_header('Connection', 'close')
            self.end_headers()
            return

        if path == '/chunked':
            self.send_response(200)
            self.send_header('Content-Type', 'application/octet-stream')
            self.send_header('Transfer-Encoding', 'chunked')
            self.send_header('Connection', 'close')
            self.end_headers()
            if not head_only:
                step = max(1, size // 7)
                for i in range(0, size, step):
                    chunk = data[i:i + step]
                    self.wfile.write(b'%x\r\n' % len(chunk))
                    self.wfile.write(chunk)
                    self.wfile.write(b'\r\n')
                self.wfile.write(b'0\r\n\r\n')
            return

        # Any Range header is answered 206 - including bytes=0-, which is what
        # the first segment of a file asks for. A 200 there would be read as
        # "the server ignored Range" and refused.
        if rng is not None:
            self.send_response(206)
            self.send_header('Content-Range', 'bytes %d-%d/%d' % (start, end, size))
        else:
            self.send_response(200)
        self.send_header('Content-Type', 'application/octet-stream')
        self.send_header('Content-Length', str(end - start + 1))
        self.send_header('Connection', 'close')
        self.end_headers()
        if head_only:
            return

        if path == '/slowseg':
            # A big file, ranged, at a rate slow enough that a test can pause a
            # download that is genuinely mid-flight. Localhost otherwise
            # delivers a gigabyte before the pause request is even parsed, which
            # is why the bug this endpoint exists to catch never showed up in
            # the smoke test.
            rate = float(q.get('mbps', ['4'])[0]) * 1024 * 1024
            step = 65536
            dt = step / rate
            for pos in range(start, end + 1, step):
                self.wfile.write(payload_at(pos, min(step, end + 1 - pos)))
                self.wfile.flush()
                time.sleep(dt)
            return

        body = data[start:end + 1]
        if path == '/slow':
            step = max(1, len(body) // 20)
            for i in range(0, len(body), step):
                self.wfile.write(body[i:i + step])
                self.wfile.flush()
                time.sleep(0.05)
            return
        self.wfile.write(body)

    def checksum(self, size):
        return hashlib.sha256(payload(size)).hexdigest()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--port', type=int, default=9001)
    ap.add_argument('--tls', action='store_true')
    ap.add_argument('--cert')
    ap.add_argument('--key')
    args = ap.parse_args()

    httpd = ThreadingHTTPServer(('127.0.0.1', args.port), Handler)
    if args.tls:
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
        ctx.load_cert_chain(args.cert, args.key)
        httpd.socket = ctx.wrap_socket(httpd.socket, server_side=True)
    threading.Thread(target=httpd.serve_forever, daemon=True).start()
    sys.stderr.write('mockdl listening on %d (tls=%s)\n' % (args.port, args.tls))
    try:
        while True:
            time.sleep(3600)
    except KeyboardInterrupt:
        pass


if __name__ == '__main__':
    main()
