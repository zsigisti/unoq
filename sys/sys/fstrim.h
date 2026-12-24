/* Tell the disk which blocks of a file system are free.  MIT license, see LICENSE. */
#ifndef _SYS_FSTRIM_H_
#define _SYS_FSTRIM_H_
#include <sys/ioccom.h>
#include <sys/types.h>

struct fs_trim {
	uint32_t	group;		/* cylinder group; ENOENT: past the last */
	uint32_t	runs;		/* out: free extents passed on */
	uint64_t	minbytes;	/* leave shorter ones alone */
	uint64_t	bytes;		/* out */
};
/* on any file of the file system, root only */
#define FIOFSTRIM	_IOWR('f', 110, struct fs_trim)
#endif
