/*
X360_LOCAL_SOURCE.H

Which datagrams a socket bound for 127.0.0.1 takes (x360_net.c). XNet binds
nothing to 127.0.0.1 alone, so such a socket is bound to every address and
anything on the network can reach it. The game itself only ever reaches it
from one of its own sockets on this console, so a datagram is taken only
when it comes from the console's own address and from a port one of the
game's own sockets is bound to. Anything else is left out before the game
sees it.

Plain C, built on the host too (port/xbox360/tests).
*/

#ifndef __X360_LOCAL_SOURCE_H
#define __X360_LOCAL_SOURCE_H

/* 1 if a datagram from source_address:source_port is the game's own: the
console's address (own_address; 0 when it has none yet: nothing is taken)
and one of own_ports' count ports. Addresses and ports as the sockets give
them (network order): they are only compared */
int x360_local_source_allowed(unsigned long source_address, unsigned short source_port, unsigned long own_address,
	const unsigned short *own_ports, int count);

#endif
