/*
Which datagrams a socket bound for 127.0.0.1 takes on the console
(port/xbox360/src/x360_local_source.c): only those from the console's own
address and one of the game's own ports.
*/

#include <stdio.h>

#include "../src/x360_local_source.h"

static int failures;

#define CHECK(condition) do { if (!(condition)) { failures++; \
	fprintf(stderr, "local_source_test: line %d: %s\n", __LINE__, #condition); } } while (0)

int main(void)
{
	static const unsigned short ports[] = { 5150, 5151, 49152 };
	const unsigned long own = 0x0A000005UL, other = 0x0A000006UL;

	/* the game's own sockets */
	CHECK(x360_local_source_allowed(own, 5150, own, ports, 3));
	CHECK(x360_local_source_allowed(own, 49152, own, ports, 3));
	/* the console's address, a port that is none of the game's */
	CHECK(!x360_local_source_allowed(own, 5152, own, ports, 3));
	CHECK(!x360_local_source_allowed(own, 0, own, ports, 3));
	/* another machine, whatever its port */
	CHECK(!x360_local_source_allowed(other, 5150, own, ports, 3));
	CHECK(!x360_local_source_allowed(0x7F000001UL, 5150, own, ports, 3));
	/* no address yet, or no ports known: nothing is taken */
	CHECK(!x360_local_source_allowed(0, 5150, 0, ports, 3));
	CHECK(!x360_local_source_allowed(own, 5150, 0, ports, 3));
	CHECK(!x360_local_source_allowed(own, 5150, own, ports, 0));
	CHECK(!x360_local_source_allowed(own, 5150, own, NULL, 3));
	/* only the ports counted */
	CHECK(!x360_local_source_allowed(own, 49152, own, ports, 2));
	if (failures)
	{
		fprintf(stderr, "local_source_test: %d failed\n", failures);
		return 1;
	}
	printf("local_source_test: ok\n");
	return 0;
}
