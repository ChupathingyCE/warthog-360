/*
GAMMA_TABLE_TEST.C

display.gamma's table for the final pass (x360_gamma_table.h), as the
console builds it: at 1.0 (and at a gamma the setting cannot have) every
value goes out as it came in, the ends stay black and white, the table
never falls, and above 1.0 the dark half is lifted as 255 * (v / 255) ^
(1 / gamma) says.
*/

#include <math.h>
#include <stdio.h>

#include "x360_gamma_table.h"

static int failures;

static void check(int ok, const char *what, double gamma, int index, int value)
{
	if (!ok && failures++ < 10)
		fprintf(stderr, "gamma_table_test: %s (gamma %.2f, %d -> %d)\n", what, gamma, index, value);
}

int main(void)
{
	static const double gammas[] = { 1.0, 0.0, 20.0, 0.8, 1.2, 1.5, 2.2 };
	unsigned char table[256];
	unsigned int which;
	int index;

	for (which = 0; which < sizeof(gammas) / sizeof(gammas[0]); which++)
	{
		double gamma = gammas[which], used = x360_gamma_clamped(gamma);

		x360_gamma_table(table, gamma);
		check(table[0] == 0, "0 is not black", gamma, 0, table[0]);
		check(table[255] == 255, "255 is not white", gamma, 255, table[255]);
		for (index = 0; index < 256; index++)
		{
			int wanted = (int)floor(pow(index / 255.0, 1.0 / used) * 255.0 + 0.5);

			if (used == 1.0)
				check(table[index] == index, "1.0 changes a value", gamma, index, table[index]);
			check(table[index] == wanted, "a value is not (v / 255) ^ (1 / gamma)", gamma, index, table[index]);
			if (index)
				check(table[index] >= table[index - 1], "the table falls", gamma, index, table[index]);
			if (used > 1.0 && index && index < 255)
				check(table[index] >= index, "above 1.0 a value is darkened", gamma, index, table[index]);
		}
	}
	x360_gamma_table(table, 1.2);
	printf("gamma_table_test: %s (at 1.2: 17 -> %d, 34 -> %d, 128 -> %d)\n", failures ? "FAILED" : "ok", table[17],
		table[34], table[128]);
	return failures ? 1 : 0;
}
