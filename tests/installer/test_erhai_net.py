#!/usr/bin/env python3
# SPDX-License-Identifier: BSD-2-Clause-Patent
"""erhai-net against a stand-in for wpa_supplicant's control socket, which answers each request at its sender's address."""
import importlib.machinery
import importlib.util
from pathlib import Path
import socket
import tempfile
import threading
import unittest

REPO = Path(__file__).resolve().parents[2]


def load():
    loader = importlib.machinery.SourceFileLoader('erhai_net', str(REPO / 'boot/installer/erhai-net'))
    spec = importlib.util.spec_from_loader('erhai_net', loader)
    module = importlib.util.module_from_spec(spec)
    loader.exec_module(module)
    return module


class ControlSocket(unittest.TestCase):
    def test_requests_get_their_replies(self):
        net = load()
        with tempfile.TemporaryDirectory() as tmp:
            net.CTRL = Path(tmp)
            server = socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM)
            server.bind(str(net.CTRL / 'wlan0'))
            replies = {'STATUS': 'wpa_state=COMPLETED\nssid=home\nip_address=10.0.0.2\n'}

            def answer():
                for _ in replies:
                    request, sender = server.recvfrom(4096)
                    server.sendto(replies[request.decode()].encode(), sender)
            thread = threading.Thread(target=answer, daemon=True)
            thread.start()
            wpa = net.Supplicant('wlan0')
            self.assertEqual(wpa.status(), {'wpa_state': 'COMPLETED', 'ssid': 'home', 'ip_address': '10.0.0.2'})
            thread.join(5)
            server.close()


if __name__ == '__main__':
    unittest.main()
