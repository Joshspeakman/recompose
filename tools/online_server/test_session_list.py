"""server.py's session list against the real server on a loopback port: announcing, the list, and the code given out
only with the password's hash. Run: python3 -m unittest test_session_list (from this folder)."""
import hashlib
import os
import socket
import subprocess
import sys
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))


def pw(p):
    return hashlib.sha256(('room:' + p).encode()).hexdigest()[:16].encode()


class Client:
    def __init__(self, port):
        self.s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); self.s.settimeout(2)
        self.s.connect(('127.0.0.1', port)); self.nonce = b'\0' * 8

    def ask(self, kind, body):
        for _ in range(3):
            self.s.send(b'XP\x01' + bytes((kind,)) + self.nonce + body)
            r = self.s.recv(4096)
            if r[3] == 4:                       # CHALLENGE: again, with its number
                self.nonce = r[4:12]; continue
            return r[3], r[4:]
        raise AssertionError('no answer')

    def announce(self, code, name, password=None, mode=1):
        h = pw(password) if password else b''
        return self.ask(1, bytes((mode, len(code))) + code.encode() + bytes((len(name),)) + name.encode() + bytes((len(h),)) + h)

    def rooms(self, mode=0):
        kind, body = self.ask(2, bytes((mode,)))
        assert kind == 5, kind
        return [l.split('\t') for l in body.decode().splitlines()]

    def reveal(self, lid, password=None):
        h = pw(password) if password else b''
        return self.ask(3, lid.encode() + bytes((len(h),)) + h)


class ListTest(unittest.TestCase):
    def setUp(self):
        s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM); s.bind(('127.0.0.1', 0)); self.port = s.getsockname()[1]; s.close()
        self.p = subprocess.Popen([sys.executable, os.path.join(HERE, 'server.py'), '--port', str(self.port), '--bind', '127.0.0.1'],
                                  stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        time.sleep(0.6)

    def tearDown(self):
        self.p.terminate(); self.p.wait(timeout=5)

    def test_listed_sessions_and_their_codes(self):
        c = Client(self.port)
        k, open_id = c.announce('friday-ops', 'Friday Ops'); self.assertEqual(k, 7)
        k, locked_id = c.announce('secret-ops', 'Locked Ops', 'hunter2', mode=2); self.assertEqual(k, 7)
        rooms = sorted(c.rooms())
        self.assertEqual(rooms, sorted([[open_id.decode(), 'Friday Ops', '0', '16', '0', '1'], [locked_id.decode(), 'Locked Ops', '0', '2', '1', '2']]))
        self.assertEqual([r[1] for r in c.rooms(mode=2)], ['Locked Ops'])
        self.assertEqual(c.reveal(open_id.decode()), (6, b'friday-ops'))
        self.assertEqual(c.reveal(locked_id.decode()), (8, b'wrong password'))
        self.assertEqual(c.reveal(locked_id.decode(), 'hunter3'), (8, b'wrong password'))
        self.assertEqual(c.reveal(locked_id.decode(), 'hunter2'), (6, b'secret-ops'))
        self.assertEqual(c.reveal('BBBBBB'), (8, b'that session is no longer listed'))

    def test_a_request_without_its_number_gets_only_a_number(self):
        c = Client(self.port)
        c.s.send(b'XP\x01\x02' + b'\0' * 8 + b'\0')
        r = c.s.recv(4096)
        self.assertEqual(r[3], 4)


if __name__ == '__main__':
    unittest.main()
