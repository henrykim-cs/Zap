#!/usr/bin/env bash
# Apply a wireless-link profile to the loopback interface with the kernel's netem.
# This is real packet-level emulation (delay, jitter, loss and a rate cap), unlike
# linksim, which is a userspace proxy. It needs root and the sch_netem module.
#
#   sudo scripts/netem_profiles.sh wifi6        # or: 5g_mid | 5g_edge | bt_classic
#   ./build/tcp_server --port 9000 &
#   ./build/load_client --port 9000 --conns 64 --duration 10
#   sudo scripts/netem_profiles.sh clear        # always undo it afterwards
#
# Loopback carries both directions through one qdisc, so each packet is delayed once
# per direction: the one-way delay is half the profile's RTT, and the rate is the
# slower of up and down. Values mirror scripts/link_profiles.json.
set -euo pipefail

dev=lo
case "${1:-}" in
  wifi6)      delay=3;    jitter=2;    loss=0.2; rate=300mbit ;;
  5g_mid)     delay=12.5; jitter=7.5;  loss=0.3; rate=60mbit ;;
  5g_edge)    delay=30;   jitter=20;   loss=1.5; rate=8mbit ;;
  bt_classic) delay=22.5; jitter=12.5; loss=1.0; rate=1mbit ;;
  clear)
    tc qdisc del dev "$dev" root 2>/dev/null || true
    echo "netem cleared on $dev"
    exit 0 ;;
  *)
    echo "usage: sudo $0 wifi6|5g_mid|5g_edge|bt_classic|clear" >&2
    exit 2 ;;
esac

tc qdisc replace dev "$dev" root netem delay "${delay}ms" "${jitter}ms" distribution normal \
   loss "${loss}%" rate "$rate"
echo "netem on $dev: one-way delay ${delay} ms, jitter ${jitter} ms, loss ${loss}%, rate ${rate}"
