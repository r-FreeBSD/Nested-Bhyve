/*-
 * SPDX-License-Identifier: BSD-2-Clause
 *
 * Load vmm-restore and set hw.vmm.vmx.vept_keep=1. No other argument, path,
 * or sysctl is accepted. polkit runs this as root through pkexec.
 */

#include <sys/param.h>
#include <sys/linker.h>
#include <sys/module.h>
#include <sys/sysctl.h>

#include <err.h>
#include <string.h>
#include <unistd.h>

static int
restore_loaded(void)
{

	if (kldfind("vmm-restore.ko") >= 0)
		return (1);
	if (kldfind("vmm-restore") >= 0)
		return (1);
	return (0);
}

int
main(int argc, char **argv)
{
	int one;

	if (geteuid() != 0)
		errx(1, "start this through pkexec");
	if (argc != 2 || strcmp(argv[1], "load") != 0)
		errx(2, "usage: nested-vmm-load load");

	if (!restore_loaded()) {
		if (modfind("vmm") >= 0)
			errx(1, "another vmm module is loaded; unload it first");
		if (kldload("vmm-restore") < 0)
			err(1, "kldload vmm-restore");
	}

	one = 1;
	if (sysctlbyname("hw.vmm.vmx.vept_keep", NULL, NULL, &one,
	    sizeof(one)) != 0)
		err(1, "hw.vmm.vmx.vept_keep");
	return (0);
}
