#!/usr/bin/env python3
"""Exercise signed object reads through WADO using a loopback S3 range responder."""
from concurrent.futures import ThreadPoolExecutor
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import hashlib
import hmac
import json
import os
from pathlib import Path
import socket
import sqlite3
import struct
import subprocess
import sys
import tempfile
import threading
import time
import zipfile

sys.dont_write_bytecode = True
from test_archive_integration import write_slide, run, request, TRANSFER_SYNTAX


def exercise(binary, root):
    tree = root / 'loose'
    tree.mkdir()
    loose_paths = []
    for number in (2, 3):
        file = tree / f'{number}.dcm'
        loose_paths.append(write_slide(file, number))
        # Distinguish frames by object as well as by offset.
        data = file.read_bytes()
        file.write_bytes(data[:-24] + bytes(range(number, number + 24)))
    dcm = root / 'fixture.dcm'
    path = write_slide(dcm, 1, series=201)
    source = root / 'fixture.zip'
    with zipfile.ZipFile(source, 'w', compression=zipfile.ZIP_STORED) as archive:
        archive.write(dcm, 'fixture.dcm')
    large = root / 'large.dcm'
    large_path = write_slide(large, 4, tile_side=1024)
    repo = root / 'repo'
    run(binary, 'init', repo)
    run(binary, 'ingest', repo, '--source', source)
    run(binary, 'ingest', repo, '--source', tree)
    run(binary, 'ingest', repo, '--source', large)
    with sqlite3.connect(repo / 'archive.sqlite3') as database:
        keys = database.execute("SELECT storage_key FROM object WHERE storage_key LIKE 'objects/%'").fetchall()
    objects = {}
    for key, in keys:
        objects['/bucket/trial/' + key] = (repo / key).read_bytes()
        (repo / key).unlink()
    assert len(objects) == 4
    large.unlink()
    source.unlink()
    dcm.unlink()
    for file in tree.iterdir():
        file.unlink()

    class Store(BaseHTTPRequestHandler):
        protocol_version = 'HTTP/1.1'

        def log_message(self, *args):
            pass

        def do_GET(self):
            payload = objects[self.path]
            date = self.headers['x-amz-date']
            scope = f'{date[:8]}/de-fra-1/s3/aws4_request'
            names = 'host;range;x-amz-content-sha256;x-amz-date'
            canonical_headers = ''.join(f'{name}:{self.headers[name]}\n' for name in names.split(';'))
            empty_hash = hashlib.sha256(b'').hexdigest()
            assert self.headers['x-amz-content-sha256'] == empty_hash
            canonical = f'GET\n{self.path}\n\n{canonical_headers}\n{names}\n{empty_hash}'
            message = f'AWS4-HMAC-SHA256\n{date}\n{scope}\n{hashlib.sha256(canonical.encode()).hexdigest()}'
            signing_key = b'AWS4fixture-only'
            for component in (date[:8], 'de-fra-1', 's3', 'aws4_request'):
                signing_key = hmac.digest(signing_key, component.encode(), 'sha256')
            signature = hmac.digest(signing_key, message.encode(), 'sha256').hex()
            assert self.headers['Authorization'] == (
                f'AWS4-HMAC-SHA256 Credential=trial/{scope}, SignedHeaders={names}, Signature={signature}')
            self.server.clients.append(self.client_address)
            start, end = map(int, self.headers['Range'].removeprefix('bytes=').split('-'))
            assert 0 <= start <= end < len(payload) and end - start + 1 < len(payload)
            body = payload[start:end + 1]
            mode = self.server.mode
            if mode == 'overlap':
                # Both WADO requests must reach storage before either read can finish.
                self.server.readers.wait(timeout=5)
            if mode == 'held':
                self.server.started.set()
                assert self.server.release.wait(timeout=5)
                self.close_connection = True
                return
            self.send_response(200 if mode == 'ignored' else 206)
            if mode == 'wrong-offset':
                start += 1
            if mode == 'short':
                body = body[:-1]
            if mode == 'oversized':
                body += b'x'
            total = len(payload) + (mode == 'wrong-total')
            if mode != 'missing':
                self.send_header('Content-Range', f'bytes {start}-{end}/{total}')
            if mode == 'duplicate':
                self.send_header('Content-Range', f'bytes {start}-{end}/{len(payload)}')
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)
            if mode == 'stale':
                self.close_connection = True

    with ThreadingHTTPServer(('127.0.0.1', 0), Store) as store:
        store.clients = []
        store.mode = 'valid'
        store.readers = threading.Barrier(2)
        store.started = threading.Event()
        store.release = threading.Event()
        threading.Thread(target=store.serve_forever, daemon=True).start()
        with socket.socket() as reservation:
            reservation.bind(('127.0.0.1', 0))
            port = reservation.getsockname()[1]
        env = dict(os.environ, AWS_ACCESS_KEY_ID='trial', AWS_SECRET_ACCESS_KEY='fixture-only',
                   AWS_REGION='de-fra-1', NO_PROXY='127.0.0.1', no_proxy='127.0.0.1')
        base = f'http://127.0.0.1:{store.server_port}/bucket/trial'
        server = subprocess.Popen([binary, 'serve', str(repo), '--port', str(port),
                                   '--s3-base', base, '--workers', '1'], env=env)
        try:
            for attempt in range(100):
                try:
                    if request(port, '/health')[0] == 200:
                        break
                except ConnectionRefusedError:
                    time.sleep(.05)
                assert server.poll() is None
            assert request(port, path + '/metadata')[0] == 200
            accept = f'multipart/related; type="application/octet-stream"; transfer-syntax={TRANSFER_SYNTAX}'
            for number, loose_path in enumerate(loose_paths, start=2):
                assert request(port, loose_path + '/metadata')[0] == 200
                status, _, body = request(port, loose_path + '/frames/2,1', accept)
                assert status == 200
                assert bytes(range(number, number + 12)) in body
                assert bytes(range(number + 12, number + 24)) in body
            assert len(store.clients) == 4 and len(set(store.clients)) == 1
            store.clients.clear()
            for loose_path in loose_paths:
                assert request(port, loose_path + '/frames/1,2', accept)[0] == 200
            assert len(store.clients) == 2 and len(set(store.clients)) == 1
            store.mode = 'overlap'
            with ThreadPoolExecutor(max_workers=2) as pool:
                reads = [pool.submit(request, port, p + '/frames/1,2', accept) for p in loose_paths]
                for number, read in enumerate(reads, start=2):
                    status, _, body = read.result()
                    assert status == 200
                    assert bytes(range(number, number + 12)) in body
                    assert bytes(range(number + 12, number + 24)) in body
            # Cancel while the object store is still waiting. The client reset
            # must release the cache pin and reservation before the GET ends.
            store.mode = 'held'
            try:
                with socket.create_connection(('127.0.0.1', port)) as client:
                    linger = struct.pack('hh' if os.name == 'nt' else 'ii', 1, 0)
                    client.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, linger)
                    client.sendall((f'GET {path}/frames/1 HTTP/1.1\r\n'
                                    f'Host: localhost\r\nAccept: {accept}\r\n\r\n').encode())
                    assert store.started.wait(timeout=3)
                    assert json.loads(request(port, '/health')[2])['responseBytesReserved'] > 0
                limit = time.monotonic() + 3
                while json.loads(request(port, '/health')[2])['responseBytesReserved']:
                    assert time.monotonic() < limit, 'S3 read survived client reset'
                    time.sleep(.02)
            finally:
                store.release.set()
            # Keep a 12 MiB multipart response backpressured. The sole worker
            # must still serve a small frame, and close must release the budget.
            store.mode = 'valid'
            with socket.socket() as stalled:
                stalled.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4096)
                stalled.settimeout(10)
                stalled.connect(('127.0.0.1', port))
                stalled.sendall((f'GET {large_path}/frames/1,2,1,2 HTTP/1.1\r\n'
                                 f'Host: localhost\r\nAccept: {accept}\r\n\r\n').encode())
                assert stalled.makefile('rb', buffering=0).readline().strip() == b'HTTP/1.1 200 OK'
                status, _, body = request(port, path + '/frames/1', accept)
                assert status == 200 and bytes(range(12)) in body
                assert json.loads(request(port, '/health')[2])['responseBytesReserved'] >= 12 * 1024**2
            limit = time.monotonic() + 3
            while json.loads(request(port, '/health')[2])['responseBytesReserved']:
                assert time.monotonic() < limit, 'stalled response reservation survived disconnect'
                time.sleep(.02)
            for mode in ('valid', 'stale', 'short', 'oversized', 'wrong-offset', 'wrong-total',
                         'missing', 'duplicate', 'ignored', 'valid'):
                store.mode = mode
                status, headers, body = request(port, path + '/frames/2,1,2', accept)
                if mode not in ('valid', 'stale'):
                    assert status != 200, mode
                    continue
                assert status == 200, (status, body[:100])
                boundary = headers['Content-Type'].split('boundary=')[1].encode()
                parts = body.split(b'--' + boundary)[1:-1]
                assert [part.split(b'\r\n\r\n', 1)[1][:-2] for part in parts] == [
                    bytes(range(12, 24)), bytes(range(12)), bytes(range(12, 24))]
        finally:
            server.terminate()
            server.wait(timeout=10)
            store.shutdown()


if __name__ == '__main__':
    with tempfile.TemporaryDirectory() as temp:
        exercise(str(Path(sys.argv[1]).resolve()), Path(temp))
