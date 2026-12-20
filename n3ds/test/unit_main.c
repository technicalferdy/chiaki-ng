// SPDX-License-Identifier: LicenseRef-AGPL-3.0-only-OpenSSL

/*
 * Runs chiaki's unit tests (test/) on the 3DS, to check that the crypto and
 * protocol code behaves the same with libctru/mbedtls as on desktop.
 * Start it with "3dslink -s" to get the output on the PC.
 */

#include <3ds.h>

#include <malloc.h>
#include <stdio.h>

int chiaki_unit_main(int argc, char **argv); // test/main.c, renamed

#include <munit.h>

// Not built on 3DS: test/http.c needs socketpair() and test/takion.c needs
// SO_RCVTIMEO, which libctru doesn't have. Neither covers crypto.
MunitTest tests_http[] = {
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};
MunitTest tests_takion[] = {
	{ NULL, NULL, NULL, NULL, MUNIT_TEST_OPTION_NONE, NULL }
};

int main(void)
{
	gfxInitDefault();
	consoleInit(GFX_TOP, NULL);
	osSetSpeedupEnable(true);

	u32 *soc_buffer = memalign(0x1000, 0x100000);
	bool soc_ok = soc_buffer && R_SUCCEEDED(socInit(soc_buffer, 0x100000));
	sslcInit(0); // entropy source for mbedtls
	bool linked = soc_ok && __3dslink_host.s_addr != 0 && link3dsStdio() >= 0;

	char *args[] = { "chiaki-unit", "--color", "never", NULL };
	int r = chiaki_unit_main(3, args);
	printf("chiaki-unit finished: %s\n", r == 0 ? "ALL PASSED" : "FAILURES");
	fflush(stdout);
	fflush(stderr);

	if(!linked)
	{
		printf("Press START to exit\n");
		while(aptMainLoop())
		{
			hidScanInput();
			if(hidKeysDown() & KEY_START)
				break;
			gspWaitForVBlank();
		}
	}

	sslcExit();
	if(soc_ok)
		socExit();
	free(soc_buffer);
	gfxExit();
	return r;
}
