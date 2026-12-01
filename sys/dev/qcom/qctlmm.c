/*
 * QCM2290 TLMM pin configuration from device-tree pinctrl states (enough
 * for the QUP serial engines).  Per pin: 0x1000 apart, CFG at +0 with
 * PULL [1:0], FUNC_SEL [5:2], DRV_STRENGTH [8:6] (2 mA steps, value
 * mA/2 - 1); layout and mux numbers from Linux pinctrl-qcm2290.c.
 */
#include <sys/systm.h>
#include <machine/cpufunc.h>
#include <machine/pmap.h>
#include <dev/ofw/fdt.h>
#include <dev/ofw/openfirm.h>
#include <dev/qcom/qcom.h>

#define TLMM_NPINS	127

static vaddr_t tlmm;

/* mux value of a function on a pin; -1 if we do not know it */
static int
func_mux(const char *func, int pin)
{
	if (strcmp(func, "gpio") == 0)
		return 0;
	/* every qupN group on this SoC is the pin's first function */
	if (strncmp(func, "qup", 3) == 0)
		return 1;
	(void)pin;
	return -1;
}

static void
apply_node(int node)
{
	char pins[256], func[32];
	int len, pull = 0, drv, mux;

	len = OF_getprop(node, "pins", pins, sizeof(pins));
	if (len <= 0 || OF_getprop(node, "function", func, sizeof(func)) <= 0)
		return;
	func[sizeof(func) - 1] = 0;
	/* OF_getprop reports the full property length; a truncated copy
	 * must not be walked past the buffer */
	len = MIN(len, (int)sizeof(pins));
	pins[sizeof(pins) - 1] = 0;
	drv = OF_getpropint(node, "drive-strength", 2);
	if (OF_getproplen(node, "bias-pull-up") >= 0)
		pull = 3;
	else if (OF_getproplen(node, "bias-pull-down") >= 0)
		pull = 1;
	for (char *p = pins; p < pins + len; p += strlen(p) + 1) {
		int pin;

		if (strncmp(p, "gpio", 4) != 0)
			continue;
		pin = (int)strtol(p + 4, NULL, 10);
		if (pin < 0 || pin >= TLMM_NPINS)
			continue;
		if ((mux = func_mux(func, pin)) < 0) {
			printf("qctlmm: function %s on gpio%d unknown\n", func,
			    pin);
			continue;
		}
		uint32_t cfg = mmio_read32(tlmm + 0x1000 * pin);
		cfg &= ~0x1ffU;
		cfg |= (uint32_t)pull | ((uint32_t)mux << 2) |
		    ((uint32_t)(drv / 2 - 1) << 6);
		mmio_write32(tlmm + 0x1000 * pin, cfg);
	}
}

/* Apply pinctrl state `state` ("default") of device node `node`. */
int
qctlmm_apply_pinctrl(int node, const char *state)
{
	char names[128], prop[16];
	uint32_t ph[8];
	int idx = 0, len, n;

	if (tlmm == 0) {
		int t = fdt_find_compatible("qcom,qcm2290-tlmm");
		struct fdt_reg reg;

		if (t <= 0 || fdt_get_reg(fdt_node(t), 0, &reg))
			return -1;
		tlmm = pmap_mapdev(reg.addr, reg.size);
	}
	len = OF_getprop(node, "pinctrl-names", names, sizeof(names));
	if (len > 0) {
		char *p = names;

		names[sizeof(names) - 1] = 0;
		len = MIN(len, (int)sizeof(names));
		while (p < names + len && strcmp(p, state) != 0) {
			p += strlen(p) + 1;
			idx++;
		}
		if (p >= names + len)
			return -1;		/* no such state */
	}
	snprintf(prop, sizeof(prop), "pinctrl-%d", idx);
	n = OF_getpropintarray(node, prop, ph, sizeof(ph));
	for (int i = 0; i < n / 4; i++) {
		int s = OF_getnodebyphandle(ph[i]);

		if (s <= 0)
			continue;
		apply_node(s);
		for (int c = OF_child(s); c; c = OF_peer(c))
			apply_node(c);
	}
	return 0;
}

/* Drive TLMM pin `pin` as a GPIO output at level `on`. */
void
qctlmm_gpio_out(int pin, int on)
{
	if (tlmm == 0 || pin < 0 || pin >= TLMM_NPINS)
		return;
	/* function 0 (gpio), 2 mA, output enable (bit 9) */
	mmio_write32(tlmm + 0x1000 * pin, (1U << 9));
	mmio_write32(tlmm + 0x1000 * pin + 4, on ? 2 : 0);
}

/* --- gpio(4) controller: /dev/gpio0 --- */

#include <sys/malloc.h>
#include <sys/queue.h>
#include <sys/gpio.h>
#include <dev/gpio/gpiovar.h>

#define TLMM_OE		(1U << 9)
#define TLMM_IN		(1U << 0)
#define TLMM_OUT	(1U << 1)

static int
tlmm_pin_read(void *cookie, int pin)
{
	return mmio_read32(tlmm + 0x1000 * pin + 4) & TLMM_IN;
}

static void
tlmm_pin_write(void *cookie, int pin, int val)
{
	mmio_write32(tlmm + 0x1000 * pin + 4, val ? TLMM_OUT : 0);
}

/* GPIO_PIN_* flags -> TLMM CFG: function 0 (gpio), 2 mA, OE, bias */
static void
tlmm_pin_ctl(void *cookie, int pin, int flags)
{
	uint32_t cfg = mmio_read32(tlmm + 0x1000 * pin);

	cfg &= ~(0x1ffU | TLMM_OE);
	if (flags & GPIO_PIN_PULLUP)
		cfg |= 3;
	else if (flags & GPIO_PIN_PULLDOWN)
		cfg |= 1;
	if (flags & GPIO_PIN_OUTPUT)
		cfg |= TLMM_OE;
	mmio_write32(tlmm + 0x1000 * pin, cfg);
}

static struct gpio_chipset_tag tlmm_gc = {
	NULL, tlmm_pin_read, tlmm_pin_write, tlmm_pin_ctl
};

/* Register the TLMM pins as /dev/gpio0 (from main, after autoconf). */
void
qctlmm_gpio_attach(void)
{
	gpio_pin_t *pins;

	if (tlmm == 0) {
		int t = fdt_find_compatible("qcom,qcm2290-tlmm");
		struct fdt_reg reg;

		if (t <= 0 || fdt_get_reg(fdt_node(t), 0, &reg))
			return;
		tlmm = pmap_mapdev(reg.addr, reg.size);
	}
	pins = malloc(TLMM_NPINS * sizeof(*pins), M_DEVBUF, M_WAITOK | M_ZERO);
	for (int i = 0; i < TLMM_NPINS; i++) {
		uint32_t cfg = mmio_read32(tlmm + 0x1000 * i);

		pins[i].pin_num = i;
		pins[i].pin_caps = GPIO_PIN_INPUT | GPIO_PIN_OUTPUT |
		    GPIO_PIN_PULLUP | GPIO_PIN_PULLDOWN;
		pins[i].pin_flags = (cfg & TLMM_OE) ? GPIO_PIN_OUTPUT :
		    GPIO_PIN_INPUT;
		pins[i].pin_state = (mmio_read32(tlmm + 0x1000 * i + 4) &
		    TLMM_OUT) ? 1 : 0;
	}
	gpio_register(&tlmm_gc, pins, TLMM_NPINS);
}
