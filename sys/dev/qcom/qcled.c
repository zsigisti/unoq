/*
 * UNO Q status LEDs, for debugging without a console.  The user RGB LED
 * (TLMM GPIO 41/42/60, active high) and the red "panic" LED (GPIO 39):
 *   red      kernel running (set in initarm)
 *   green    reached the scheduler
 *   blue     toggles once a second from the clock tick
 *   white    reset requested
 *   panic    panic()
 * TLMM layout from Linux pinctrl-qcm2290.c: 0x1000 per pin, CTL at +0
 * (function [5:2], drive [8:6], OE bit 9), IO at +4 (output bit 1).
 */
#include <sys/systm.h>
#include <machine/cpufunc.h>
#include <machine/pmap.h>
#include <dev/ofw/fdt.h>
#include <dev/ofw/openfirm.h>

#define TLMM_PA		0x00500000
#define PIN_R		41
#define PIN_G		42
#define PIN_B		60
#define PIN_PANIC	39

static vaddr_t tlmm;

static void
pin(int n, int on)
{
	if (tlmm == 0)
		return;
	/* GPIO function, 8 mA, output enabled */
	mmio_write32(tlmm + 0x1000 * n, (3U << 6) | (1U << 9));
	mmio_write32(tlmm + 0x1000 * n + 4, on ? 2 : 0);
}

void
led_init(void)
{
	if (!OF_is_compatible(OF_peer(0), "arduino,imola"))
		return;
	tlmm = pmap_mapdev(TLMM_PA, 0x1000 * 128);
	pin(PIN_R, 1);
	pin(PIN_G, 0);
	pin(PIN_B, 0);
	pin(PIN_PANIC, 0);
}

void
led_rgb(int r, int g, int b)
{
	pin(PIN_R, r);
	pin(PIN_G, g);
	pin(PIN_B, b);
}

void
led_tick(void)
{
	static int on;
	if (tlmm) {
		on = !on;
		pin(PIN_B, on);
	}
}

void
led_panic(void)
{
	pin(PIN_PANIC, 1);
}
