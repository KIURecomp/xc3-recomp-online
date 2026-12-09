# Multiplayer relay

Run `xc3.exe --relay` to listen on TCP and UDP port 24873. Set `mp_port` and `mp_password` in `xc3.ini` to override the defaults.

Protocol v1 uses little-endian fields. TCP frames start with a 32-bit length and an 8-bit message type. The relay
provides a UDP session cookie over TCP. A player entering a map or joining a party receives the latest poses.
The message definitions are in [runtime/mp.h](../runtime/mp.h).
