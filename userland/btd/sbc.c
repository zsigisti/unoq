/*
 * btd: SBC encoder (A2DP specification, appendix B), for the one format we
 * use: joint stereo, 8 subbands, 16 blocks, loudness allocation.
 * MIT license, see LICENSE.
 */
#include <math.h>
#include <string.h>
#include "sbc.h"

#define SB	8
#define BLOCKS	16

/* half of the prototype filter; the other half mirrors it */
static const float proto[41] = {
	0.00000000e+00f, 1.56575398e-04f, 3.43256425e-04f, 5.54620202e-04f,
	8.23919506e-04f, 1.13992507e-03f, 1.47640169e-03f, 1.78371725e-03f,
	2.01182542e-03f, 2.10371989e-03f, 1.99454554e-03f, 1.61656283e-03f,
	9.02154502e-04f, -1.78805361e-04f, -1.64973098e-03f, -3.49717454e-03f,
	5.65949473e-03f, 8.02941163e-03f, 1.04584443e-02f, 1.27472335e-02f,
	1.46525263e-02f, 1.59045603e-02f, 1.62208471e-02f, 1.53184106e-02f,
	1.29371806e-02f, 8.85757540e-03f, 2.92408442e-03f, -4.91578024e-03f,
	-1.46404076e-02f, -2.61098752e-02f, -3.90751381e-02f, -5.31873032e-02f,
	6.79989431e-02f, 8.29847578e-02f, 9.75753918e-02f, 1.11196689e-01f,
	1.23264548e-01f, 1.33264415e-01f, 1.40753505e-01f, 1.45389847e-01f,
	1.46955068e-01f
};
static float win[80], cosine[SB][16];

void
sbc_init(struct sbc *s, int rate, int bitpool)
{
	memset(s, 0, sizeof(*s));
	s->rate = rate;
	s->bitpool = bitpool;
	s->at = 0;
	for (int i = 0; i < 80; i++) {
		/* symmetric, once the sign that turns every 16 is undone */
		int j = i <= 40 ? i : 80 - i;

		win[i] = (i / 16 + j / 16) & 1 ? -proto[j] : proto[j];
	}
	for (int k = 0; k < SB; k++)
		for (int i = 0; i < 16; i++)
			cosine[k][i] = (float)cos((k + 0.5) * (i - 4) *
			    3.14159265358979323846 / 8);
}

size_t
sbc_size(const struct sbc *s)
{
	return 4 + SB + (SB + BLOCKS * (size_t)s->bitpool + 7) / 8;
}

/* eight new samples to one value per subband; x[0] is the newest sample */
static void
analyse(const float *x, float *out)
{
	float y[16];

	for (int i = 0; i < 16; i++)
		y[i] = win[i] * x[i] + win[i + 16] * x[i + 16] +
		    win[i + 32] * x[i + 32] + win[i + 48] * x[i + 48] +
		    win[i + 64] * x[i + 64];
	for (int k = 0; k < SB; k++) {
		float t = 0;

		for (int i = 0; i < 16; i++)
			t += cosine[k][i] * y[i];
		out[k] = t;
	}
}

/* the smallest n with every |sample| < 2^(n+1) */
static int
scale(float v[BLOCKS][SB], int sb)
{
	float m = 0;
	int n = 0;

	for (int b = 0; b < BLOCKS; b++)
		if (fabsf(v[b][sb]) > m)
			m = fabsf(v[b][sb]);
	while (n < 15 && m >= (float)(2 << n))
		n++;
	return n;
}

/* share the bit pool out over the subbands of both channels */
static void
allocate(const struct sbc *s, int sf[2][SB], int bits[2][SB])
{
	static const int8_t offset[SB] = { -4, 0, 0, 0, 0, 0, 1, 2 };
	int need[2][SB], max = 0, count = 0, slices = 0, slice;

	for (int c = 0; c < 2; c++)
		for (int k = 0; k < SB; k++) {
			int l = sf[c][k] - offset[k];

			need[c][k] = sf[c][k] == 0 ? -5 : l > 0 ? l / 2 : l;
			if (need[c][k] > max)
				max = need[c][k];
		}
	slice = max + 1;
	do {
		slice--;
		count += slices;
		slices = 0;
		for (int c = 0; c < 2; c++)
			for (int k = 0; k < SB; k++) {
				if (need[c][k] > slice + 1 &&
				    need[c][k] < slice + 16)
					slices++;
				else if (need[c][k] == slice + 1)
					slices += 2;
			}
	} while (count + slices < s->bitpool);
	if (count + slices == s->bitpool) {
		count += slices;
		slice--;
	}
	for (int c = 0; c < 2; c++)
		for (int k = 0; k < SB; k++) {
			int b = need[c][k] - slice;

			bits[c][k] = b < 2 ? 0 : b > 16 ? 16 : b;
		}
	for (int k = 0; k < SB && count < s->bitpool; k++)
		for (int c = 0; c < 2 && count < s->bitpool; c++) {
			if (bits[c][k] >= 2 && bits[c][k] < 16) {
				bits[c][k]++;
				count++;
			} else if (need[c][k] == slice + 1 &&
			    s->bitpool > count + 1) {
				bits[c][k] = 2;
				count += 2;
			}
		}
	for (int k = 0; k < SB && count < s->bitpool; k++)
		for (int c = 0; c < 2 && count < s->bitpool; c++)
			if (bits[c][k] < 16) {
				bits[c][k]++;
				count++;
			}
}

static uint8_t
crc8(uint8_t crc, unsigned v, int n)
{
	while (n-- > 0) {
		int top = (crc >> 7) ^ (v >> n & 1);

		crc = (uint8_t)(crc << 1 ^ (top ? 0x1d : 0));
	}
	return crc;
}

size_t
sbc_encode(struct sbc *s, const int16_t *pcm, uint8_t *out)
{
	float v[2][BLOCKS][SB], mid[BLOCKS][SB], side[BLOCKS][SB];
	int sf[2][SB], bits[2][SB], join = 0, nacc = 0;
	uint32_t acc = 0;
	uint8_t *p = out, crc;

	for (int b = 0; b < BLOCKS; b++) {
		if (s->at == 0) {	/* the memory runs downwards */
			for (int c = 0; c < 2; c++)
				memmove(&s->x[c][128], &s->x[c][0],
				    72 * sizeof(float));
			s->at = 128;
		}
		s->at -= 8;
		for (int c = 0; c < 2; c++) {
			for (int i = 0; i < 8; i++)
				s->x[c][s->at + 7 - i] =
				    pcm[2 * (8 * b + i) + c];
			analyse(&s->x[c][s->at], v[c][b]);
		}
	}
	for (int k = 0; k < SB; k++) {
		int m, d;

		sf[0][k] = scale(v[0], k);
		sf[1][k] = scale(v[1], k);
		if (k == SB - 1)	/* never joined */
			break;
		for (int b = 0; b < BLOCKS; b++) {
			mid[b][k] = (v[0][b][k] + v[1][b][k]) / 2;
			side[b][k] = (v[0][b][k] - v[1][b][k]) / 2;
		}
		m = scale(mid, k);
		d = scale(side, k);
		/* scale factors are logarithms: this compares bits needed */
		if (m + d >= sf[0][k] + sf[1][k])
			continue;
		join |= 0x80 >> k;
		sf[0][k] = m;
		sf[1][k] = d;
		for (int b = 0; b < BLOCKS; b++) {
			v[0][b][k] = mid[b][k];
			v[1][b][k] = side[b][k];
		}
	}
	allocate(s, sf, bits);

	*p++ = 0x9c;
	*p++ = (uint8_t)((s->rate == 48000 ? 3 : 2) << 6 | 3 << 4 | 3 << 2 | 1);
	*p++ = (uint8_t)s->bitpool;
	crc = crc8(crc8(crc8(0x0f, out[1], 8), out[2], 8), (unsigned)join, 8);
	p++;
	*p++ = (uint8_t)join;
	for (int c = 0; c < 2; c++)
		for (int k = 0; k < SB; k += 2) {
			*p = (uint8_t)(sf[c][k] << 4 | sf[c][k + 1]);
			crc = crc8(crc, *p++, 8);
		}
	out[3] = crc;
	for (int b = 0; b < BLOCKS; b++)
		for (int c = 0; c < 2; c++)
			for (int k = 0; k < SB; k++) {
				int n = bits[c][k], levels = (1 << n) - 1, q;

				if (n == 0)
					continue;
				q = (int)((v[c][b][k] /
				    (float)(2 << sf[c][k]) + 1.f) *
				    (float)levels / 2.f);
				q = q < 0 ? 0 : q >= levels ? levels - 1 : q;
				acc = acc << n | (uint32_t)q;
				nacc += n;
				while (nacc >= 8) {
					nacc -= 8;
					*p++ = (uint8_t)(acc >> nacc);
				}
			}
	if (nacc > 0)
		*p++ = (uint8_t)(acc << (8 - nacc));
	while (p < out + sbc_size(s))
		*p++ = 0;
	return (size_t)(p - out);
}
