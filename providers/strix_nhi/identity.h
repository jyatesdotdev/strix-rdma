/* SPDX-License-Identifier: GPL-2.0-only */
#ifndef STRIX_NHI_IDENTITY_H
#define STRIX_NHI_IDENTITY_H
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <limits.h>

static bool strix_ends_with(const char *s, const char *suffix)
{
	size_t n = strlen(s), m = strlen(suffix);

	return n >= m && !strcmp(s + n - m, suffix);
}
/* UNKNOWN is not a match: require the native service's real sysfs driver or,
 * for a rail group (one device over both cables), the faux device the driver
 * makes its parent, named strix_nhi-<peer token>-<serial>. Only kernel code
 * can create a faux device. */
static bool strix_identity(const char *name, uint32_t abi, uint32_t driver_id,
                           const char *ibdev_path)
{
	const char *digits, *base;
	char path[PATH_MAX], resolved[PATH_MAX];
	int len;

	if (abi != 1 || driver_id != 0 || strncmp(name, "strix_nhi", 9))
		return false;
	digits = name + 9;
	if (!*digits) return false;
	for (; *digits; digits++)
		if (*digits < '0' || *digits > '9') return false;
	len = snprintf(path, sizeof(path), "%s/device/driver", ibdev_path);
	if (len < 0 || (size_t)len >= sizeof(path) || !realpath(path, resolved))
		return false;
	if (strix_ends_with(resolved, "/bus/thunderbolt/drivers/strix_nhi"))
		return true;
	if (!strix_ends_with(resolved, "/bus/faux/drivers/faux_driver"))
		return false;
	len = snprintf(path, sizeof(path), "%s/device", ibdev_path);
	if (len < 0 || (size_t)len >= sizeof(path) || !realpath(path, resolved))
		return false;
	base = strrchr(resolved, '/');
	return base && !strncmp(base + 1, "strix_nhi-", 10);
}
#endif
