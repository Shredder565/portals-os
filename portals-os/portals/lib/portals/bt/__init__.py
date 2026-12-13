"""portals-bluetooth: the Portals Bluetooth service, and its clients.

  mgmt      the kernel's Bluetooth Management API: frames, events, socket
  att       ATT PDUs and a small blocking GATT client
  hogp      HID over GATT: LE mice and keyboards -> /dev/uhid
  uhid      /dev/uhid events
  classic   SDP and HIDP: classic (BR/EDR) mice and keyboards -> kernel HIDP
  sockets   the kernel side (L2CAP, HIDP, uhid); tests replace it
  store     paired devices, root-only (/var/lib/portals/bt)
  bluez     bonds from/to BlueZ (/var/lib/bluetooth)
  devclass  device icons from Class of Device / Appearance
  api       JSON-lines socket /run/portals/bt.sock: server, client, pairing
  daemon    the service (portals-bluetooth)
  cli       `portals bt`
  frontend  the state the Settings page and Quick Settings read from bluetoothctl
  ask       pairing questions as windows (Qt)
"""
