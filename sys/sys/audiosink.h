/*
 * /dev/audiosink: the far end of /dev/audio0 (sys/dev/audio.c), for the
 * daemon that has a loudspeaker.  One opener.  read(2) returns the mixed
 * sound that is due, 44.1 kHz stereo s16le, or fails with EAGAIN when there
 * is none; poll(2) says when there is.
 */
#ifndef _SYS_AUDIOSINK_H_
#define _SYS_AUDIOSINK_H_
#include <sys/ioccom.h>

/* 1: a loudspeaker is connected, 0: not any more.  Closing means 0 too. */
#define AUDIOSINK_READY	_IOW('A', 200, int)

#endif
