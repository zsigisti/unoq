/* SBC, the audio coding every Bluetooth speaker knows.  MIT license. */
#ifndef SBC_H
#define SBC_H
#include <stddef.h>
#include <stdint.h>

#define SBC_SAMPLES	128		/* per channel and frame */
#define SBC_MAXFRAME	(13 + 2 * 250)

struct sbc {
	int	 rate;			/* 44100 or 48000 */
	int	 bitpool;		/* 2 to 250 */
	float	 x[2][200];	/* the filter's memory */
	int	 at;
};
void	 sbc_init(struct sbc *, int, int);
size_t	 sbc_size(const struct sbc *);
/* SBC_SAMPLES stereo samples to one frame; its size */
size_t	 sbc_encode(struct sbc *, const int16_t *, uint8_t *);
#endif
