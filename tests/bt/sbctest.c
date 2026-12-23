/*
 * The SBC encoder against libsbc: its decoder must accept every frame, and
 * give back the signal about as well as after libsbc's own encoder.
 */
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sbc/sbc.h>
#undef SBC_H
#define sbc_encode my_encode
#define sbc_init my_init
#define sbc my_sbc
#include "../../userland/btd/sbc.h"
#include "../../userland/btd/sbc.c"
#undef sbc_encode
#undef sbc_init
#undef sbc
#define FRAMES	1500
#define N	(FRAMES * 128)

static int16_t in[2 * N], a[2 * N], b[2 * N];

/* dB, after the codec's delay */
static double snr(const int16_t *o)
{ double best = -99;
  for (int d = 0; d <= 160; d++) { double s = 0, e = 0;
	for (int i = 2000; i < 2 * (N - 400); i++) {
		double x = in[i], y = o[i + 2 * d]; s += x * x; e += (x - y) * (x - y); }
	double r = 10 * log10((s + 1e-9) / (e + 1e-9)); if (r > best) best = r; }
  return best; }

int main(void)
{ static const char *name[] = { "sines", "noise", "square, full scale", "quiet", "silence", "left only" };
  int bad = 0;
  for (int t = 0; t < 6; t++) for (int bp = 35; bp <= 53; bp += 18) for (int r = 0; r < 2; r++) {
	int rate = r ? 48000 : 44100; srand(1);
	for (int i = 0; i < N; i++) { double w = 2 * M_PI * i / rate, l = 0, q = 0;
		switch (t) {
		case 0: l = 9000 * sin(440 * w) + 5000 * sin(3100 * w); q = 9000 * sin(442 * w); break;
		case 1: l = rand() % 40000 - 20000; q = rand() % 40000 - 20000; break;
		case 2: l = q = sin(700 * w) > 0 ? 32767 : -32768; break;
		case 3: l = 20 * sin(1000 * w); q = 20 * sin(500 * w); break;
		case 5: l = 20000 * sin(1000 * w); break; }
		in[2 * i] = (int16_t)l; in[2 * i + 1] = (int16_t)q; }
	struct my_sbc m; sbc_t e, d1, d2; uint8_t f[600]; size_t w; ssize_t el; int err = 0;
	my_init(&m, rate, bp); sbc_init(&e, 0); sbc_init(&d1, 0); sbc_init(&d2, 0);
	e.frequency = r ? SBC_FREQ_48000 : SBC_FREQ_44100; e.mode = SBC_MODE_JOINT_STEREO;
	e.subbands = SBC_SB_8; e.blocks = SBC_BLK_16; e.allocation = SBC_AM_LOUDNESS; e.bitpool = bp;
	for (int i = 0; i < FRAMES; i++) {
		size_t n = my_encode(&m, in + 256 * i, f);
		if (n != sbc_size(&m) || sbc_decode(&d1, f, n, a + 256 * i, 512, &w) != (ssize_t)n || w != 512) err++;
		n = (size_t)sbc_encode(&e, in + 256 * i, 512, f, sizeof f, &el);
		sbc_decode(&d2, f, (size_t)el, b + 256 * i, 512, &w); }
	sbc_finish(&e); sbc_finish(&d1); sbc_finish(&d2);
	double x = t == 4 ? 0 : snr(a), y = t == 4 ? 0 : snr(b);
	for (int i = 0; t == 4 && i < 2 * N; i++) if (abs(a[i]) > 1) err++;
	int ok = err == 0 && x > y - 1; bad += !ok;
	printf("%-18s %d bitpool %d: %5.1f dB, libsbc %5.1f dB%s\n", name[t], rate, bp, x, y, ok ? "" : "  FAIL"); }
  return bad != 0; }
