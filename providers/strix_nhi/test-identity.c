// SPDX-License-Identifier: GPL-2.0-only
#include <assert.h>
#include <unistd.h>
#include "identity.h"
int main(int argc, char **argv)
{
	char driver[PATH_MAX];
	assert(argc == 5);
	/* A rail group's faux parent is accepted; another faux device, or a
	 * driver merely named like faux_driver elsewhere, is not. */
	assert(strix_identity("strix_nhi1", 1, 0, argv[2]));
	assert(!strix_identity("strix_nhi1", 1, 0, argv[3]));
	assert(!strix_identity("strix_nhi1", 1, 0, argv[4]));
	assert(!strix_identity("strix_nhi1", 2, 0, argv[2]));
	puts("ok - a rail group's faux strix_nhi- parent binds; other faux devices do not");
	assert(strix_identity("strix_nhi0", 1, 0, argv[1]));
	assert(snprintf(driver, sizeof(driver), "%s/device/driver", argv[1]) < (int)sizeof(driver));
	assert(!unlink(driver));
	assert(!symlink("/tmp", driver));
	assert(!strix_identity("strix_nhi0", 1, 0, argv[1]));
	puts("ok - UNKNOWN/name/ABI alone cannot bind an unrelated parent driver");
	return 0;
}
