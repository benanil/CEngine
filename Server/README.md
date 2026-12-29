# Relay server for co-op rooms

`relay.py` opens a named room for a hosted game and introduces the players who type that name to the host. They then try to
talk directly (UDP hole punching); where the routers do not allow that, the relay passes their packets. No address to
type, no router setup. It never reads the game's data, and it keeps nothing on disk.

One UDP port: **27961**. Python 3 only, no packages.

## Oracle Cloud, step by step

### 1. Account

1. Open https://www.oracle.com/cloud/free/ and press **Start for free**.
2. Give your e-mail, country and name. It usually asks for a card to check who you are.
3. **Home region**: pick the one closest to the players (from Turkey: Frankfurt, Milan or similar). It cannot be changed
   later, and the free machine exists only there.

### 2. The machine

1. In the console: menu, **Compute**, **Instances**, **Create instance**.
2. Name: `relay`.
3. **Image**: press *Change image*, pick **Canonical Ubuntu** (the newest LTS).
4. **Shape**: press *Change shape*, *Specialty and previous generation* (or *AMD*), pick **VM.Standard.E2.1.Micro**,
   marked *Always Free eligible*.
5. **Networking**: leave *Create new virtual cloud network*, and make sure **Assign a public IPv4 address** is on.
6. **SSH keys**: *Generate a key pair for me*, **Save private key** (and keep it safe, it is the only way in).
7. **Create**. After a minute the state is *Running*. Write down the **Public IP address**.

### 3. Open the port in Oracle's network

1. On the instance page press the **subnet** link (under *Primary VNIC*).
2. **Security Lists**, *Default Security List*, **Add Ingress Rules**:
   * Source CIDR: `0.0.0.0/0`
   * IP Protocol: **UDP**
   * Destination Port Range: `27961`
3. **Add Ingress Rules**.

### 4. Install

In PowerShell on your PC, from `C:\cengine`. Replace `KEY` with the path of the saved key and `IP` with the public
address.

```powershell
icacls KEY /inheritance:r /grant:r "$($env:USERNAME):R"
```

```powershell
scp -i KEY Server/relay.py Server/setup.sh ubuntu@IP:
```

```powershell
ssh -i KEY ubuntu@IP "sudo sh setup.sh"
```

It ends with `done: udp port 27961`. The relay now starts by itself after every reboot.

### 5. Tell the game

* For yourself: in the game, **Host** or **Join** screen, field **Relay server**, type the public IP.
* As the default for everyone: put the IP in `RELAY_SERVER` at the top of `Source/Game/NetGame.c` and build. Friends
  then only type the room name. Other places to run it: [OWN_SERVER.md](OWN_SERVER.md).

On the **Host** screen type a **Room name** (3 to 23 characters) or leave it empty for a random code, then host. The
friend chooses **Join** and picks the room in the list, or types its name. Capitals and extra spaces do not matter.

A **Password** on the Host screen locks the room: the list shows `[locked]` and asks for it. The relay gets only a hash of
the password, never the text. A locked room is joined through the relay only, not by the search or an address on the
local network.

## Looking after it

```powershell
ssh -i KEY ubuntu@IP "systemctl status relay --no-pager; journalctl -u relay -n 30 --no-pager"
```

### Update after `relay.py` changed

On your PC, from `C:\cengine`, with the key file and the server's address:

```powershell
scp -i KEY Server/relay.py Server/setup.sh ubuntu@IP:
```

```powershell
ssh -i KEY ubuntu@IP "sudo sh setup.sh"
```

It ends with `done: udp port 27961`. The script installs the new file and restarts the service; open rooms are dropped
and hosts have to host again. No firewall change is needed, the port is the same.

* **Idle machines can be taken back.** Oracle may stop an Always Free instance that stays under 20% CPU and network use
  for 7 days, which a relay for a few friends will. If it happens, start it again in the console. Check Oracle's
  current *Always Free Resources* page: the terms have changed before.
* Keep the public IP: it stays while the instance exists (or reserve one under *Networking*, *Reserved public IPs*).

## Limits

500 games at once, 4 per address, 3 players besides the host, 4 MB/s per game. A player with a direct connection costs
the server only the keepalives. A relayed one sends everything through it, so its distance adds to the ping; strict
routers (common on mobile networks) end up there. The game log says `direct path open` or `back through the relay`.

Everybody who uses the relay sees the list of rooms, and with a direct connection the host and each player see each
other's public IP address: lock the room with a password when strangers should stay out. The list shows the first 32
rooms. 10 wrong passwords a minute per address, then it has to wait. The packets are not encrypted, so somebody who can
read them can try passwords against the hash on their own PC: do not reuse an important password.

## Without Oracle

Any Linux machine with a public IP works the same way: `sudo sh setup.sh`, open UDP 27961.
To try it on one PC: `python Server/relay.py`, relay server `127.0.0.1` in the game.
