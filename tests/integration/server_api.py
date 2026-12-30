#!/usr/bin/env python3
"""Checks the hot update of the keep-alive hook, getSnap with force and close_streams with a real MediaServer.

Run it by hand, it takes about 30 seconds and is not a part of ctest or the CI:
    python3 tests/integration/server_api.py --server <path of MediaServer>
Only the standard library of Python is needed: ffmpeg is replaced by a small script, and the server only binds loopback.

It is not a unit test, because what matters is when the hook is really requested, which files are written, returned and deleted,
and whether the streams are really closed. The conditions are only a few lines inside the server, so testing them alone does not
cover this.
"""
import argparse
from concurrent.futures import ThreadPoolExecutor
import configparser
from contextlib import contextmanager
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
from pathlib import Path
import re
import secrets
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time
import urllib.parse
import urllib.request

import av1_rtmp_metadata as integration

# Each picture is different; exits with an error if the file "fail" exists. The pictures requested at the same time are written before
# any of them is read by the server, so a file shared by several requests is always noticed.
FAKE_FFMPEG = '''import os, sys, time
if os.path.exists(os.path.join(os.path.dirname(os.path.abspath(__file__)), 'fail')):
    sys.exit(1)
with open(sys.argv[2], 'wb') as out:
    out.write(b'picture %d %d' % (os.getpid(), time.time_ns()))
time.sleep(0.3)
'''


def expect(ok, message):
    if not ok:
        raise RuntimeError(message)


class HookServer(ThreadingHTTPServer):
    def __init__(self):
        self.requests = []
        super().__init__(('127.0.0.1', 0), self.Handler)
        threading.Thread(target=self.serve_forever, daemon=True).start()

    def url(self, path):
        return 'http://127.0.0.1:%d%s' % (self.server_port, path)

    def received(self, path, seconds, count=None):
        """Times of the requests of the path in the next seconds, returns once there are count requests."""
        begin = time.monotonic()
        while True:
            times = [when for name, when in list(self.requests) if name == path and when >= begin]
            if time.monotonic() - begin >= seconds or (count and len(times) >= count):
                return times
            time.sleep(0.05)

    class Handler(BaseHTTPRequestHandler):
        def do_POST(self):
            self.rfile.read(int(self.headers['Content-Length']))
            self.server.requests.append((self.path, time.monotonic()))
            body = b'{"code":0}'
            self.send_response(200)
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)

        def log_message(self, *args):
            pass


class Api:
    def __init__(self, port, rtsp_port, secret):
        self.rtsp_port = rtsp_port
        self.base = 'http://127.0.0.1:%d/index/api/' % port
        self.secret = secret

    def get(self, name, **params):
        url = self.base + name + '?' + urllib.parse.urlencode({'secret': self.secret, **params})
        with urllib.request.urlopen(url, timeout=20) as response:
            return response.headers.get('Content-Type', ''), response.read()

    def set_config(self, **params):
        result = json.loads(self.get('setServerConfig', **{'hook.' + key: value for key, value in params.items()})[1])
        expect(result['code'] == 0 and result['changed'] == len(params), 'setServerConfig failed: %s' % result)

    def snap(self, **params):
        content_type, body = self.get('getSnap', url='rtmp://127.0.0.1/live/test', timeout_sec=10, expire_sec=100, **params)
        return body if content_type.startswith('image/jpeg') else json.loads(body)


def check_keepalive(api, hook, work):
    """The server is started with the hook enabled and an interval of 100 seconds."""
    api.set_config(alive_interval=1)
    expect(len(hook.received('/a', 6, 2)) == 2, 'a shorter interval does not take effect')

    api.set_config(alive_interval=4)
    # The first one may be scheduled by the previous interval. 2 seconds is far from both intervals, so a slow machine does not matter.
    times = hook.received('/a', 15, 3)
    expect(len(times) == 3 and times[2] - times[1] > 2, 'a longer interval does not take effect')

    api.set_config(alive_interval=1, on_server_keepalive=hook.url('/b'))
    expect(len(hook.received('/b', 6, 2)) == 2, 'another url does not take effect')

    for name, stop, resume in (('interval of 0', {'alive_interval': 0}, {'alive_interval': 1}),
                               ('empty url', {'on_server_keepalive': ''}, {'on_server_keepalive': hook.url('/b')}),
                               ('disabled hook', {'enable': 0}, {'enable': 1})):
        api.set_config(**stop)
        # A request may be on the way when the configuration is changed.
        time.sleep(0.5)
        count = len(hook.requests)
        time.sleep(2.5)
        expect(len(hook.requests) == count, name + ': the keep-alive is still reported')
        api.set_config(**resume)
        expect(hook.received('/b', 6, 1), name + ': the keep-alive is not resumed')


def check_force_snap(api, hook, work):
    """The server has several threads, otherwise the pictures would be taken one by one."""
    def files():
        return {path.relative_to(work): path.read_bytes() for path in (work / 'snap').rglob('*') if path.is_file()}

    cached = api.snap()
    expect(isinstance(cached, bytes) and cached.startswith(b'picture'), 'getSnap failed: %s' % cached)
    expect(api.snap() == cached, 'the cached picture should be returned without force')
    before = files()

    with ThreadPoolExecutor(8) as pool:
        pictures = list(pool.map(lambda _: api.snap(force=1), range(8)))
    expect(all(isinstance(picture, bytes) for picture in pictures), 'force failed: %s' % pictures)
    expect(len(set(pictures + [cached])) == 9, 'each request with force should return its own new picture')
    expect(files() == before, 'the cache is changed or a temporary file is left by force')

    (work / 'fail').touch()
    result = api.snap(force=1)
    expect(isinstance(result, dict) and result['code'] != 0 and result['msg'], 'an error is expected if force fails, but got %s' % result)
    expect(files() == before, 'the cache is changed or a temporary file is left after force failed')
    expect(api.snap() == cached, 'the cached picture should be returned after force failed')


def publish(port, stream):
    """Publishes a stream with one PCMA track over RTSP, it is online as long as the returned socket is open."""
    sdp = ('v=0\r\no=- 0 0 IN IP4 127.0.0.1\r\ns=test\r\nc=IN IP4 127.0.0.1\r\nt=0 0\r\n'
           'm=audio 0 RTP/AVP 8\r\na=rtpmap:8 PCMA/8000/1\r\na=control:streamid=0\r\n')
    url = 'rtsp://127.0.0.1:%d/live/%s.sdp' % (port, stream)
    sock = socket.create_connection(('127.0.0.1', port), timeout=5)

    def request(method, url, header='', body=''):
        sock.sendall(('%s %s RTSP/1.0\r\nCSeq: 1\r\n%sContent-Length: %d\r\n\r\n%s' % (method, url, header, len(body), body)).encode())
        response = sock.recv(4096).decode()
        expect(response.startswith('RTSP/1.0 200'), '%s failed: %s' % (method, response))
        return response

    session = re.search(r'Session: *(\w+)', request('ANNOUNCE', url, 'Content-Type: application/sdp\r\n', sdp)).group(1)
    header = 'Session: %s\r\n' % session
    request('SETUP', url + '/streamid=0', header + 'Transport: RTP/AVP/TCP;unicast;interleaved=0-1\r\n')
    request('RECORD', url, header)
    for i in range(20):
        rtp = struct.pack('!BBHII', 0x80, 8, i, i * 160, 1) + b'a' * 160
        sock.sendall(struct.pack('!BBH', ord('$'), 0, len(rtp)) + rtp)
    return sock


def check_close_streams(api, hook, work):
    """The server has only one thread, so the request is handled in the owner thread of the streams."""
    def online(stream):
        return len(json.loads(api.get('getMediaList', app='live', stream=stream)[1]).get('data', []))

    def wait_for(condition):
        for _ in range(100):
            if condition():
                return True
            time.sleep(0.05)
        return False

    publishers = [publish(api.rtsp_port, stream) for stream in ('close_a', 'close_b')]
    count = 4  # fmp4, rtmp, rtsp and ts
    expect(wait_for(lambda: online('close_a') == count and online('close_b') == count), 'the streams are not online')
    result = json.loads(api.get('close_streams', app='live', stream='close_a', force=1)[1])
    expect(result == {'code': 0, 'count_hit': count, 'count_closed': count}, 'close_streams failed: %s' % result)
    expect(wait_for(lambda: online('close_a') == 0), 'the stream is not closed')
    expect(online('close_b') == count, 'another stream is closed')
    result = json.loads(api.get('close_streams', app='live', stream='close_a', force=1)[1])
    expect(result == {'code': 0, 'count_hit': 0, 'count_closed': 0}, 'unexpected result without matching streams: %s' % result)
    for publisher in publishers:
        publisher.close()


def print_log(work):
    for path in sorted(work.glob('server-*.log')):
        print('---- the end of %s ----' % path.name)
        print('\n'.join(path.read_text(errors='replace').splitlines()[-40:]), flush=True)


def exit_on_sigterm(*args):
    # The default action does not clean up anything. Another SIGTERM must not interrupt the cleanup.
    signal.signal(signal.SIGTERM, signal.SIG_IGN)
    sys.exit(128 + signal.SIGTERM)


@contextmanager
def defer_sigterm():
    """SIGTERM takes effect in the end, instead of interrupting the code inside."""
    pending = []
    previous = signal.signal(signal.SIGTERM, lambda *args: pending.append(args))
    try:
        yield
    finally:
        signal.signal(signal.SIGTERM, previous)
        if pending:
            exit_on_sigterm()


@contextmanager
def media_server(server, hook, threads):
    """Starts a server in a temporary directory, both are cleaned up in the end."""
    directory = tempfile.TemporaryDirectory(prefix='zlm-api-')
    with directory as tmp:
        work = Path(tmp).resolve()
        (work / 'ffmpeg.py').write_text(FAKE_FFMPEG)
        cfg = configparser.ConfigParser(interpolation=None)
        cfg.optionxform = str
        cfg.read(integration.ROOT / 'conf/config.ini', encoding='utf-8-sig')
        for key in cfg['hook']:
            if key.startswith('on_'):
                cfg['hook'][key] = ''
        with socket.socket() as sock:
            sock.bind(('127.0.0.1', 0))
            rtsp_port = sock.getsockname()[1]
        overrides = {
            'general': {'listen_ip': '127.0.0.1'},
            'api': {'secret': secrets.token_hex(16), 'snapRoot': str(work / 'snap') + '/'},
            # The paths may have spaces. The server is started in the directory of ffmpeg.py.
            'ffmpeg': {'bin': sys.executable, 'snap': '"%s" ffmpeg.py "%s" "%s"', 'log': str(work / 'ffmpeg.log')},
            'hook': {'enable': '1', 'on_server_keepalive': hook.url('/a'), 'alive_interval': '100'},
            'http': {'sslport': '0', 'rootPath': str(work)},
            'rtmp': {'sslport': '0'},
            'rtsp': {'port': str(rtsp_port), 'sslport': '0'},
            'protocol': {'enable_hls': '0', 'enable_hls_fmp4': '0', 'enable_mp4': '0', 'enable_rtsp': '1', 'enable_rtmp': '1',
                         'enable_ts': '1', 'enable_fmp4': '1'},
            'rtp_proxy': {'port': '0'},
            'rtc': {'port': '0', 'tcpPort': '0', 'signalingPort': '0', 'signalingSslPort': '0', 'icePort': '0', 'iceTcpPort': '0'},
            'srt': {'port': '0'},
            'shell': {'port': '0'},
        }
        for section, values in overrides.items():
            if section not in cfg:
                cfg.add_section(section)
            cfg[section].update(values)

        processes = []

        def start(command, name):
            command[command.index('-t') + 1] = str(threads)
            with (work / (name + '.log')).open('w') as log, defer_sigterm():
                process = subprocess.Popen(command, cwd=work, stdout=log, stderr=subprocess.STDOUT)
                processes.append(process)
            return process

        try:
            try:
                _, http_port, _ = integration.start_server(server, cfg, work, start)
            except RuntimeError:
                print_log(work)
                raise
            yield Api(http_port, rtsp_port, cfg['api']['secret']), work
        finally:
            with defer_sigterm():
                for process in processes:
                    if process.poll() is None:
                        process.terminate()
                        try:
                            process.wait(timeout=10)
                        except subprocess.TimeoutExpired:
                            process.kill()
                            process.wait()
                directory.cleanup()


def main():
    signal.signal(signal.SIGTERM, exit_on_sigterm)
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('--server', type=Path, required=True)
    server = parser.parse_args().server.resolve()
    hook = HookServer()
    failed = 0
    for threads, checks in ((1, (check_keepalive, check_close_streams)), (4, (check_force_snap,))):
        with media_server(server, hook, threads) as (api, work):
            for check in checks:
                try:
                    check(api, hook, work)
                    print('PASS: ' + check.__name__, flush=True)
                except (RuntimeError, OSError) as ex:
                    print('FAIL: %s: %s' % (check.__name__, ex), flush=True)
                    print_log(work)
                    failed += 1
    hook.shutdown()
    return failed


if __name__ == '__main__':
    sys.exit(main())
