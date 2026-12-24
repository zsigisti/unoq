/* /dev/mpss, the modem processor (qcmpss.c).  MIT license, see LICENSE. */
#ifndef _SYS_MPSSIO_H_
#define _SYS_MPSSIO_H_
#include <sys/ioccom.h>

#define MPSSIOCSTOP	_IO('M', 1)	/* stop it: it can be started again */
#define MPSSIOCCRASH	_IO('M', 2)	/* let the Wi-Fi firmware crash (a test) */
#endif
