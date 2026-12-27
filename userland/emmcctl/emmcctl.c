/*
 * emmcctl: show or switch the eMMC driver's transfer mode.
 *
 *   emmcctl [-f /dev/rsd0c] [stat | pio | dma | inject | injectq | injectw]
 *
 * "inject" makes the next DMA command fail (a test of the PIO fallback;
 * DMA then stays off until reboot); "injectq" the next queued
 * request, "injectw" the next queued write (the command queue then stays off).
 */
#include <sys/types.h>
#include <sys/ioctl.h>
#include <err.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "sdhcio.h"

int
main(int argc, char *argv[])
{
	const char *dev = "/dev/rsd0c", *cmd = "stat";
	struct sdhc_dmastat st;
	int c, fd, v;

	while ((c = getopt(argc, argv, "f:")) != -1) {
		if (c != 'f') {
			fprintf(stderr, "usage: emmcctl [-f rawdev] "
			    "[stat|pio|dma|inject|injectq|injectw]\n");
			return 2;
		}
		dev = optarg;
	}
	if (optind < argc)
		cmd = argv[optind];
	if ((fd = open(dev, O_RDONLY)) == -1)
		err(1, "%s", dev);
	if (strcmp(cmd, "pio") == 0 || strcmp(cmd, "dma") == 0) {
		v = cmd[0] == 'p' ? SDHC_MODE_PIO : SDHC_MODE_DMA;
		if (ioctl(fd, SDHCIOCSMODE, &v) == -1)
			err(1, "set %s", cmd);
	} else if (strcmp(cmd, "inject") == 0 ||
	    strcmp(cmd, "injectq") == 0 || strcmp(cmd, "injectw") == 0) {
		v = cmd[6] == 0 ? 1 : cmd[6] == 'q' ? 2 : 3;
		if (ioctl(fd, SDHCIOCINJECT, &v) == -1)
			err(1, "inject");
	} else if (strcmp(cmd, "stat") != 0)
		errx(2, "unknown command %s", cmd);
	if (ioctl(fd, SDHCIOCGSTAT, &st) == -1)
		err(1, "%s: not an eMMC on sdhc", dev);
	printf("mode=%s dma_ok=%d dma_dead=%d dma_bits=%d desc=%d "
	    "verify_left=%d\n", st.mode == SDHC_MODE_DMA ? "dma" : "pio",
	    st.dma_ok, st.dma_dead, st.dma_bits, st.desc_size, st.verify_left);
	printf("dma_rd=%llu dma_wr=%llu pio_rd=%llu pio_wr=%llu\n",
	    (unsigned long long)st.dma_cmds[0], (unsigned long long)st.dma_cmds[1],
	    (unsigned long long)st.pio_cmds[0], (unsigned long long)st.pio_cmds[1]);
	printf("dma_rd_kb=%llu dma_wr_kb=%llu pio_rd_kb=%llu pio_wr_kb=%llu\n",
	    (unsigned long long)st.dma_bytes[0] / 1024,
	    (unsigned long long)st.dma_bytes[1] / 1024,
	    (unsigned long long)st.pio_bytes[0] / 1024,
	    (unsigned long long)st.pio_bytes[1] / 1024);
	printf("dma_errors=%llu verified=%llu\n",
	    (unsigned long long)st.dma_errors, (unsigned long long)st.verified);
	if (st.mode != SDHC_MODE_DMA)
		printf("reason=%s\n", st.reason);
	return 0;
}
