#!/bin/sh
# installs relay.py as a service that starts with the machine. run on the server: sudo sh setup.sh
set -e
PORT=27961
DIR=$(dirname "$(readlink -f "$0")")

command -v python3 >/dev/null || { echo "python3 is missing"; exit 1; }
install -D -m 644 "$DIR/relay.py" /opt/relay/relay.py

cat > /etc/systemd/system/relay.service <<EOF
[Unit]
Description=Game relay
After=network.target

[Service]
ExecStart=/usr/bin/env python3 /opt/relay/relay.py --port $PORT
Restart=always
DynamicUser=yes

[Install]
WantedBy=multi-user.target
EOF
systemctl daemon-reload
systemctl enable --now relay
systemctl restart relay

# the firewall inside the machine, the one of Oracle's network is opened in the web console
if command -v firewall-cmd >/dev/null && firewall-cmd --state >/dev/null 2>&1; then
    firewall-cmd --permanent --add-port=$PORT/udp
    firewall-cmd --reload
elif command -v iptables >/dev/null; then
    iptables -C INPUT -p udp --dport $PORT -j ACCEPT 2>/dev/null || iptables -I INPUT -p udp --dport $PORT -j ACCEPT
    if command -v netfilter-persistent >/dev/null; then netfilter-persistent save; fi
fi

sleep 1
systemctl --no-pager status relay | head -5
echo "done: udp port $PORT"
