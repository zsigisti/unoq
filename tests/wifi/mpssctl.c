/* mpssctl stop|crash: what modemd and wifiwatch must get over */
#include <sys/ioctl.h>
#include <sys/mpssio.h>
#include <err.h>
#include <fcntl.h>
#include <string.h>

int
main(int argc, char **argv)
{
	int fd = open("/dev/mpss", O_RDONLY);

	if (argc != 2 || (strcmp(argv[1], "stop") && strcmp(argv[1], "crash")))
		errx(2, "usage: mpssctl stop|crash");
	if (fd < 0 || ioctl(fd, strcmp(argv[1], "stop") ? MPSSIOCCRASH :
	    MPSSIOCSTOP) < 0)
		err(1, "/dev/mpss");
	return 0;
}
