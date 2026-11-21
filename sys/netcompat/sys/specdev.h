/* OpenBSD's <sys/specdev.h>: unoq keeps CLONE_SHIFT in <sys/conf.h> */
#include <sys/conf.h>
#define CLONE_MAPSZ	(CLONE_MAX / 8)	/* bytes in a clone unit bitmap */
