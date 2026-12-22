/*
X360_LOCAL_SOURCE.C

x360_local_source.h's check.
*/

#include "x360_local_source.h"

int x360_local_source_allowed(unsigned long source_address, unsigned short source_port, unsigned long own_address,
	const unsigned short *own_ports, int count)
{
	int index;

	if (!own_address || source_address != own_address || !source_port || !own_ports)
		return 0;
	for (index = 0; index < count; index++)
	{
		if (own_ports[index] == source_port)
			return 1;
	}
	return 0;
}
