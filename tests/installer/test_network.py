#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""The HTTP proxy typed on the Wi-Fi screen: the server's checks of it, and every request of the session through it
(erhai-net's clock, the release's archives, Apple's members and FCS key, the installer's own image)."""
import importlib.machinery
import importlib.util
import json
import os
from pathlib import Path
import runpy
import socket
import subprocess
import sys
import tempfile
import threading
import unittest
from unittest import mock
import urllib.request

REPO = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(REPO / 'tools/installer'))
import setup_server as setup  # noqa: E402

PROXY_VARIABLES = ('http_proxy', 'https_proxy', 'HTTP_PROXY', 'HTTPS_PROXY', 'all_proxy', 'ALL_PROXY', 'no_proxy',
                   'NO_PROXY')
# erhai-self-image as the tablet runs it, with its two inputs from the tablet's files read from the test's.
SELF_IMAGE = '''
import pathlib, runpy, sys
files = {'/etc/erhai-installer.json': sys.argv[1], '/proc/cmdline': sys.argv[2]}
read = pathlib.Path.read_text
pathlib.Path.read_text = lambda self, *a, **k: read(pathlib.Path(files.get(str(self), self)), *a, **k)
sys.argv = sys.argv[3:]
runpy.run_path(sys.argv[0], run_name='__main__')
'''


class Proxy(threading.Thread):
    """An HTTP proxy that keeps the first line of each request and refuses it."""

    def __init__(self):
        super().__init__(daemon=True)
        self.socket = socket.create_server(('127.0.0.1', 0))
        self.port = self.socket.getsockname()[1]
        self.lines = []

    def run(self):
        while True:
            try:
                connection, _ = self.socket.accept()
            except OSError:
                return
            with connection, connection.makefile('rb') as stream:
                lines = iter(stream.readline, b'')
                first = next(lines, b'').decode().strip()
                if not first:
                    continue
                self.lines.append(first)
                for line in lines:
                    if line in (b'\r\n', b'\n'):
                        break
                connection.sendall(b'HTTP/1.1 502 Bad Gateway\r\nContent-Length: 0\r\nConnection: close\r\n\r\n')

    def stop(self):
        # Closing alone leaves accept() blocked on a descriptor number the next test's socket may take over:
        # shutdown wakes it, and the join keeps this proxy from accepting that socket's connections.
        self.socket.shutdown(socket.SHUT_RDWR)
        self.socket.close()
        self.join()


def erhai_net():
    loader = importlib.machinery.SourceFileLoader('erhai_net', str(REPO / 'boot/installer/erhai-net'))
    module = importlib.util.module_from_spec(importlib.util.spec_from_loader('erhai_net', loader))
    loader.exec_module(module)
    return module


class SessionProxy(unittest.TestCase):
    def setUp(self):
        environment = mock.patch.dict(os.environ)
        environment.start()
        self.addCleanup(environment.stop)
        for name in PROXY_VARIABLES:
            os.environ.pop(name, None)
        self.addCleanup(urllib.request.install_opener, None)
        self.proxy = Proxy()
        self.proxy.start()
        self.addCleanup(self.proxy.stop)
        self.dir = Path(tempfile.mkdtemp())
        self.addCleanup(subprocess.run, ['rm', '-rf', str(self.dir)])
        self.calls = self.dir / 'calls'
        net = self.dir / 'erhai-net'
        net.write_text(f'#!/bin/sh\necho "$@" >>{self.calls}\n[ "$2" = no-dns ] && {{ echo dns; exit 1; }}\nexit 0\n')
        net.chmod(0o755)
        self.sent = []
        self.server = setup.Server(self.sent.append, net=str(net), release={}, reboot=lambda action: None,
                                   installer_options={}, mark=lambda: None)
        self.server.confirm = lambda: dict(screen='confirm')

    def join(self, proxy, ssid='home'):
        self.server.handle(dict(action='wifi_connect', ssid=ssid, psk='secret', proxy=proxy))
        message = json.loads(self.sent[-1])
        return message.get('error') or message['screen']

    def test_every_request_of_the_session_goes_through_the_proxy(self):
        # A request before the proxy is typed leaves urllib an opener without one.
        page = self.dir / 'page'
        page.write_text('')
        urllib.request.urlopen(page.as_uri()).close()
        self.assertEqual(self.join(f'http://127.0.0.1:{self.proxy.port}'), 'confirm')

        erhai_net().set_clock()
        assembly = runpy.run_path(str(REPO / 'tools/build-support/tablet.py'))
        with self.assertRaises(OSError):
            assembly['_get']('https://release.example/erhai-prebuilt.tar.zst', self.dir / 'archive',
                             assembly['Progress'](None, 'download', 1))
        with self.assertRaises(OSError):
            runpy.run_path(str(REPO / 'tools/fetch-inputs.py'))['request']('https://updates.cdn-apple.com/r.ipsw', 0, 1)
        with self.assertRaises(OSError):
            runpy.run_path(str(REPO / 'tools/apple_aea.py'))['fcs_key_pem'](
                {'com.apple.wkms.fcs-key-url': b'https://wkms-public.apple.com/fcs-keys/key'})
        meta, cmdline = self.dir / 'meta.json', self.dir / 'cmdline'
        meta.write_text(json.dumps(dict(url='https://release.example/installer.img')))
        cmdline.write_text('erhai.initrd_sha256=00\n')
        image = subprocess.run([sys.executable, '-c', SELF_IMAGE, meta, cmdline, REPO / 'boot/installer/erhai-self-image',
                                self.dir / 'installer.img'], capture_output=True, text=True)
        self.assertNotEqual(image.returncode, 0)

        self.assertEqual([line.split()[:2] for line in self.proxy.lines], [
            ['HEAD', 'http://connectivitycheck.gstatic.com/generate_204'], ['CONNECT', 'release.example:443'],
            ['CONNECT', 'updates.cdn-apple.com:443'], ['CONNECT', 'wkms-public.apple.com:443'],
            ['CONNECT', 'release.example:443']])

    def test_an_empty_field_takes_the_proxy_away(self):
        self.assertEqual(self.join(f'127.0.0.1:{self.proxy.port}'), 'confirm')
        self.assertEqual(os.environ.get('https_proxy'), f'http://127.0.0.1:{self.proxy.port}')
        self.assertEqual(self.join(''), 'confirm')
        self.assertFalse(set(PROXY_VARIABLES) & set(os.environ))

    def test_a_proxy_not_host_and_port_is_refused_before_joining(self):
        for typed in ('192.168.1.2', '192.168.1.2:0', '192.168.1.2:65536', 'socks5://192.168.1.2:1080',
                      'http://192.168.1.2:7890/', 'proxy lan:8080'):
            self.assertEqual(self.join(typed), 'proxy', typed)
        self.assertFalse(self.calls.exists())

    def test_a_proxy_that_does_not_answer_is_reported_after_joining(self):
        closed = socket.create_server(('127.0.0.1', 0))
        port = closed.getsockname()[1]
        closed.close()
        self.assertEqual(self.join(f'127.0.0.1:{port}'), 'proxy')
        self.assertEqual(self.calls.read_text().split(), ['connect', 'home', 'secret'])

    def test_a_network_without_dns_is_reported(self):
        self.assertEqual(self.join('', ssid='no-dns'), 'dns')


if __name__ == '__main__':
    unittest.main()
