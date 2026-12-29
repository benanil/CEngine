# Running your own relay server

The game comes with a default relay, used while **Relay server** says *Default server*. You can run your own instead.
It only keeps the list of rooms, checks room passwords (it never gets the text), introduces players to the host and passes packets when a direct connection fails.

You need: `relay.py` from this folder, Python 3 (no packages), and UDP port **27961** reachable by the players.

## Pick where it runs

### A Linux server (recommended)

Any machine with a public IP. For a free Oracle Cloud one, follow [README.md](README.md). On a server you already have
(Ubuntu or another distribution with systemd):

1. Open **UDP 27961** in the provider's firewall.
2. Copy the two files and install. Replace `USER` and `IP`:

```powershell
scp Server/relay.py Server/setup.sh USER@IP:
```

```powershell
ssh -t USER@IP "sudo sh setup.sh"
```

It ends with `done: udp port 27961` and starts again after a reboot.

### Your own Windows PC

The PC has to stay on while people play.

1. Allow the port, in PowerShell **as administrator**:

```powershell
New-NetFirewallRule -DisplayName "Game relay" -Direction Inbound -Protocol UDP -LocalPort 27961 -Action Allow
```

2. Start the relay from the game's source folder and leave the window open:

```powershell
python Server/relay.py
```

3. For players outside your home, forward **UDP 27961** in your router to this PC. Give them your public IP. If your
   provider puts you behind carrier NAT this cannot work: use a server instead.

## Use it

Everyone who plays together types the **same** server:

* In the game, **Host** or **Join** screen, field **Relay server**: the IP, or `IP:port`. Numbers only, host names do
  not work (`localhost` does).
* The game remembers it. Clear the field to go back to the default server.
* Hosting then shows the **Room** in the menu (Esc), and the **Join** screen lists the rooms of that server.

To build the game with your server as the default, change `RELAY_SERVER` at the top of `Source/Game/NetGame.c`.

## Check it

* One PC: run `python Server/relay.py`, type `127.0.0.1` as the relay server.
* On Linux: `journalctl -u relay -f`. A line with the number of games appears every minute while people play.
* No room shown after some seconds: the port is closed somewhere, or the address is wrong.

Another port: `python3 relay.py --port 40000`, then type `IP:40000` in the game. `setup.sh` installs for 27961.

The packets are not encrypted, and players with a direct connection see each other's public IP.
