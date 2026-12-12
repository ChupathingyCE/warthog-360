/*
X360_GAMMA_TABLE.H

display.gamma's table for the final pass (x360_video.c): what each of the
picture's 256 values becomes on its way to the screen, the value raised to
1 / gamma. Here alone, so that the host check (tests/gamma_table_test.c)
builds the table the console builds.
*/

#ifndef __X360_GAMMA_TABLE_H
#define __X360_GAMMA_TABLE_H

#include <math.h>

/* a gamma the setting may have: outside it, 1.0 (the picture as drawn) */
static __inline double x360_gamma_clamped(double gamma)
{
	return gamma > 0.1 && gamma < 10.0 ? gamma : 1.0;
}

/* table[v] = 255 * (v / 255) ^ (1 / gamma), rounded */
static __inline void x360_gamma_table(unsigned char table[256], double gamma)
{
	double power = 1.0 / x360_gamma_clamped(gamma);
	int index;

	for (index = 0; index < 256; index++)
	{
		double value = pow(index / 255.0, power) * 255.0 + 0.5;

		table[index] = (unsigned char)(value < 0.0 ? 0 : value > 255.0 ? 255 : (int)value);
	}
}

#endif
