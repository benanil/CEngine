#!/usr/bin/env python3
"""Rooms and packet relay for the co-op of the game. One UDP port, no dependencies.

A host opens a room (its own name, or a random code), with or without a password; players see the list of rooms or type
the name. The relay tells host and player each other's address so they can talk directly; until that works, or when it
never does, their datagrams pass through here. It never reads them, and it never gets a password: the host sends a hash
of it, a player proves to know it. Protocol: see Source/Network/NetSocket.c (relay part).

    python3 relay.py                 # port 27961
    python3 relay.py --port 40000
"""
import argparse
import hashlib
import hmac
import secrets
import socket
import time

MAGIC = b"CRL1"
HELLO, COOKIE, HOST, HOSTED, JOIN, JOINED, ERROR, DATA, TO, FROM, LEAVE, PEER = range(12)
LIST, ROOMS, HOSTED_LOCKED = 15, 16, 17  # 12..14 go between players, not through here
NO_GAME, FULL, BUSY, TAKEN, PASSWORD = 1, 2, 3, 4, 5

ALPHABET = "ABCDEFGHJKMNPQRSTUVWXYZ23456789"  # no 0 O 1 I L
CODE_LENGTH = 6
MAX_PACKET = 1300
NAME_BYTES = 24                   # with the terminating zero
LIST_ROOMS = 32                   # one datagram
WRONG_PER_MINUTE = 10             # passwords per address
MAX_ROOMS = 500
ROOMS_PER_IP = 4
PLAYERS_PER_ROOM = 3              # without the host
SILENT_SECONDS = 20.0
CONTROL_PER_SECOND = 30           # per address, data is not counted
ROOM_BYTES_PER_SECOND = 4 << 20   # a join sends the whole world


def room_name(raw):
    # "  my  island" and "MY ISLAND" are the same room. b"" when it is too short to be a name
    name = b" ".join(raw.split(b"\0")[0].split()).upper()[:NAME_BYTES - 1]
    return name if len(name) >= 3 else b""


class Room:
    def __init__(self, code, host, secret, now):
        self.code, self.host, self.secret = code, host, secret
        self.verifier, self.version = b"", 0   # b"": open to everybody
        self.seen = now
        self.clients = {}          # id -> [address, seen]
        self.second, self.bytes = 0, 0


class Relay:
    def __init__(self):
        self.key = secrets.token_bytes(16)
        self.rooms = {}            # code -> Room
        self.where = {}            # address -> (code, id), id 0 is the host
        self.control = {}          # ip -> [second, count]
        self.wrong = {}            # ip -> [since, count] of wrong passwords
        self.relayed = 0

    def cookie(self, address):
        # proves the sender really receives at this address, a forged one cannot be made to get traffic
        return hashlib.blake2b(f"{address[0]}:{address[1]}".encode(), key=self.key, digest_size=8).digest()

    def allowed(self, ip, now):
        entry = self.control.setdefault(ip, [int(now), 0])
        if entry[0] != int(now):
            entry[0], entry[1] = int(now), 0
        entry[1] += 1
        return entry[1] <= CONTROL_PER_SECOND

    def leave(self, address):
        code, index = self.where.pop(address, (None, None))
        room = self.rooms.get(code)
        if not room:
            return
        if index:
            room.clients.pop(index, None)
            return
        for client in room.clients.values():
            self.where.pop(client[0], None)
        del self.rooms[code]

    def host(self, address, secret, name, now, verifier=b"", version=0):
        """(room name, 0) or (None, problem)"""
        for room in self.rooms.values():
            if room.secret == secret:          # the same host again, maybe from a new port
                if room.host != address:
                    self.where.pop(room.host, None)
                    self.where[address] = (room.code, 0)
                    room.host = address
                room.seen = now
                room.verifier, room.version = verifier, version
                return room.code, 0
        if len(self.rooms) >= MAX_ROOMS or sum(r.host[0] == address[0] for r in self.rooms.values()) >= ROOMS_PER_IP:
            return None, BUSY
        if name in self.rooms:
            return None, TAKEN
        self.leave(address)
        code = name
        while not code or code in self.rooms:
            code = "".join(secrets.choice(ALPHABET) for _ in range(CODE_LENGTH)).encode()
        self.rooms[code] = Room(code, address, secret, now)
        self.rooms[code].verifier, self.rooms[code].version = verifier, version
        self.where[address] = (code, 0)
        return code, 0

    def check(self, room, proof, cookie, ip, now):
        """0 when the player may join, else the problem"""
        if not room.verifier:
            return 0
        entry = self.wrong.get(ip)
        if entry and now - entry[0] < 60 and entry[1] >= WRONG_PER_MINUTE:
            return BUSY
        if hmac.compare_digest(proof, hashlib.sha256(room.verifier + cookie).digest()[:16]):
            return 0
        if any(proof):
            if not entry or now - entry[0] >= 60:
                entry = self.wrong[ip] = [now, 0]
            entry[1] += 1
        return PASSWORD

    def join(self, address, code, now, proof=bytes(16), cookie=b""):
        room = self.rooms.get(code)
        if not room:
            return 0, NO_GAME
        problem = self.check(room, proof, cookie, address[0], now)
        if problem:
            return 0, problem
        for index, client in room.clients.items():
            if client[0] == address:
                client[1] = now
                return index, 0
        for index in range(1, PLAYERS_PER_ROOM + 1):
            if index not in room.clients:
                self.leave(address)
                room.clients[index] = [address, now]
                self.where[address] = (code, index)
                return index, 0
        return 0, FULL

    def introduce(self, send, code, index, address):
        # tells a player and the host where the other one is, so they can try to talk directly (hole punching).
        # sent on every join packet, so a lost one and a changed port are both taken care of
        host = self.rooms[code].host
        token = hashlib.blake2b(repr((code, index, host, address)).encode(), key=self.key, digest_size=8).digest()

        def peer(number, other):
            return MAGIC + bytes([PEER, number]) + socket.inet_aton(other[0]) + other[1].to_bytes(2, "big") + token

        send(peer(0, host), address)
        send(peer(index, address), host)

    def listing(self):
        # rooms with a free place first, then the newest
        rooms = sorted(reversed(list(self.rooms.values())), key=lambda r: len(r.clients) >= PLAYERS_PER_ROOM)
        shown = rooms[:LIST_ROOMS]
        data = MAGIC + bytes([ROOMS]) + len(rooms).to_bytes(2, "big") + bytes([len(shown)])
        for r in shown:
            data += r.code.ljust(NAME_BYTES, b"\0") + bytes([1 + len(r.clients), 1 + PLAYERS_PER_ROOM, bool(r.verifier)])
            data += r.version.to_bytes(2, "big")
        return data

    def forward(self, send, packet, address, now):
        code, index = self.where.get(address, (None, None))
        room = self.rooms.get(code)
        if not room:
            return
        if room.second != int(now):
            room.second, room.bytes = int(now), 0
        room.bytes += len(packet)
        if room.bytes > ROOM_BYTES_PER_SECOND:
            return
        kind = packet[4]
        if index == 0 and kind == TO and len(packet) > 6:
            client = room.clients.get(packet[5])
            if client:
                room.seen = now
                send(MAGIC + bytes([DATA]) + packet[6:], client[0])
        elif index and kind == DATA and len(packet) > 5:
            room.clients[index][1] = now
            send(MAGIC + bytes([FROM, index]) + packet[5:], room.host)
        else:
            return
        self.relayed += len(packet)

    def handle(self, send, packet, address, now):
        if len(packet) < 5 or len(packet) > MAX_PACKET or packet[:4] != MAGIC:
            return
        kind = packet[4]
        if kind in (DATA, TO):
            self.forward(send, packet, address, now)
            return
        if not self.allowed(address[0], now) or len(packet) < 32:  # requests are padded, never smaller than replies
            return
        cookie = self.cookie(address)
        if kind == HELLO or packet[5:13] != cookie:
            send(MAGIC + bytes([COOKIE]) + cookie, address)
        elif kind == HOST:
            verifier, version = b"", 0
            if len(packet) >= 63:              # older hosts send neither
                verifier = packet[45:61] if any(packet[45:61]) else b""
                version = int.from_bytes(packet[61:63], "big")
            code, problem = self.host(address, packet[13:21], room_name(packet[21:21 + NAME_BYTES]), now, verifier, version)
            # a locked room is confirmed with its own type: a host must not believe an older relay locked it
            kind = HOSTED_LOCKED if verifier else HOSTED
            send(MAGIC + (bytes([ERROR, problem]) if problem else bytes([kind]) + code), address)
        elif kind == JOIN:
            code = room_name(packet[13:13 + NAME_BYTES])
            proof = packet[37:53] if len(packet) >= 53 else bytes(16)
            index, problem = self.join(address, code, now, proof, cookie)
            send(MAGIC + bytes([ERROR, problem] if problem else [JOINED, index]), address)
            if not problem:
                self.introduce(send, code, index, address)
        elif kind == LIST:
            send(self.listing(), address)
        elif kind == LEAVE:
            self.leave(address)

    def expire(self, now):
        for room in list(self.rooms.values()):
            if now - room.seen > SILENT_SECONDS:
                self.leave(room.host)
                continue
            for client in list(room.clients.values()):
                if now - client[1] > SILENT_SECONDS:
                    self.leave(client[0])
        for ip in [ip for ip, entry in self.control.items() if now - entry[0] > 60]:
            del self.control[ip]
        for ip in [ip for ip, entry in self.wrong.items() if now - entry[0] > 60]:
            del self.wrong[ip]


def main():
    parser = argparse.ArgumentParser()
    parser.add_argument("--port", type=int, default=27961)
    port = parser.parse_args().port

    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_RCVBUF, 4 << 20)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_SNDBUF, 4 << 20)
    sock.bind(("0.0.0.0", port))
    sock.settimeout(1.0)
    print(f"relay listening on udp {port}", flush=True)

    def send(data, address):
        try:
            sock.sendto(data, address)
        except OSError:
            pass                  # an address that went away

    relay = Relay()
    check = report = time.monotonic()
    while True:
        try:
            packet, address = sock.recvfrom(2048)
        except socket.timeout:
            packet = None
        except OSError:
            packet = None         # windows reports unreachable peers here
        now = time.monotonic()
        if packet is not None:
            relay.handle(send, packet, address, now)
        if now - check >= 1.0:
            check = now
            relay.expire(now)
        if now - report >= 60.0:
            report = now
            if relay.rooms or relay.relayed:
                players = sum(len(r.clients) + 1 for r in relay.rooms.values())
                print(f"games {len(relay.rooms)}  players {players}  relayed {relay.relayed >> 20} MB last minute", flush=True)
            relay.relayed = 0


if __name__ == "__main__":
    main()
