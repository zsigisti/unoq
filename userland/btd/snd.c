/*
 * btd: what programs write to /dev/audio0 arrives here, mixed, through
 * /dev/audiosink (sys/dev/audio.c).  MIT license, see LICENSE.
 */
#include <sys/types.h>
#include <sys/ioctl.h>
#include <sys/audiosink.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <string.h>
#include <unistd.h>
#include "br.h"

static int fd = -1, was_ready;

static void
sound(int f, int rev, void *arg)
{
	(void)rev, (void)arg;
	fd_events(f, 0);		/* once; snd_state() asks again */
	snd_wanted();
}

void
snd_init(void)
{
	if ((fd = open("/dev/audiosink", O_RDONLY | O_CLOEXEC)) < 0 ||
	    fd_add(fd, 0, sound, NULL) < 0)
		blog("/dev/audiosink: %s; no /dev/audio0", strerror(errno));
}

void
snd_state(int ready, int ask)
{
	if (fd < 0)
		return;
	if (ready != was_ready && ioctl(fd, AUDIOSINK_READY, &ready) < 0)
		blog("/dev/audiosink: %s", strerror(errno));
	was_ready = ready;
	fd_events(fd, ready && ask ? POLLIN : 0);
}

int
snd_read(void *buf, size_t n)
{
	ssize_t r = fd < 0 ? -1 : read(fd, buf, n);

	if (r <= 0)
		return 0;
	if ((size_t)r < n)
		memset((char *)buf + r, 0, n - (size_t)r);
	return 1;
}
