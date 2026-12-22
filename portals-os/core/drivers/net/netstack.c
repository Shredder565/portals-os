/*
 * netstack.c - compiles the network stack (core/net) into the kernel.
 *
 * build.sh builds every .c file under core/drivers (kapi.h), but not
 * core/net; this one file pulls the stack in, so the network needs no
 * build.sh change. (Do not also add core/net/*.c to build.sh.)
 * Host unit tests (core/tests/net) compile core/net/*.c directly.
 */
#include "../../net/net.c"
#include "../../net/eth.c"
#include "../../net/ip.c"
#include "../../net/ip6.c"
#include "../../net/nd6.c"
#include "../../net/udp.c"
#include "../../net/tcp.c"
#include "../../net/dhcp.c"
#include "../../net/dhcp6.c"
#include "../../net/dns.c"
#include "../../net/sock.c"
#include "../../net/fw.c"
#include "../../net/nettest.c"
#include "../../net/sock_sys.c"
