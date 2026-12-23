# Relay server for co-op join codes

`relay.py` gives a hosted game a 6 character code and passes the packets between the host and the players who typed it.
No address to type, no router setup. It never reads the game's data, and it keeps nothing on disk.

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

* For yourself: in the game, **Host** screen, field **Relay server**, type the public IP.
* For everyone: put the IP in `RELAY_SERVER` at the top of `Source/Game/NetGame.c` and build. Friends then only type
  the code.

Host a game, open the menu (Esc): **Join code** is shown. The friend chooses **Join**, types the code, **Join**.

## Looking after it

```powershell
ssh -i KEY ubuntu@IP "systemctl status relay --no-pager; journalctl -u relay -n 30 --no-pager"
```

Update after `relay.py` changed: repeat step 4.

* **Idle machines can be taken back.** Oracle may stop an Always Free instance that stays under 20% CPU and network use
  for 7 days, which a relay for a few friends will. If it happens, start it again in the console. Check Oracle's
  current *Always Free Resources* page: the terms have changed before.
* Keep the public IP: it stays while the instance exists (or reserve one under *Networking*, *Reserved public IPs*).

## Limits

500 games at once, 4 per address, 3 players besides the host, 4 MB/s per game. All game traffic of a relayed player
goes through the server, so its distance adds to the ping. Players on the host's own network can still join directly.
The packets are not encrypted.

## Without Oracle

Any Linux machine with a public IP works the same way: `sudo sh setup.sh`, open UDP 27961.
To try it on one PC: `python Server/relay.py`, relay server `127.0.0.1` in the game.
