"""portals-netd: the Portals network service, and its clients.

  netlink   rtnetlink messages and socket (links, addresses, routes)
  dhcp      DHCPv4 packets, lease state machine, raw-socket transport
  wpa       wpa_supplicant control-socket protocol
  wifi      one Wi-Fi interface (scan, connect, auto-connect, forget)
  rfkill    Wi-Fi radio and Airplane mode
  resolv    DNS: systemd-resolved or /etc/resolv.conf
  store     saved Wi-Fi networks; NetworkManager import
  api       JSON-lines socket /run/portals/netd.sock: server, client, access rules
  loop      the select() event loop
  daemon    the service (portals-netd)
  cli       `portals net`
  frontend  the same state the Settings page reads from nmcli, from portals-netd
"""
