/*	$OpenBSD: gpio.c,v 1.17 2022/04/11 14:30:05 visa Exp $	*/

/*
 * Copyright (c) 2008 Marc Balmer <mbalmer@openbsd.org>
 * Copyright (c) 2004, 2006 Alexander Yurchenko <grange@openbsd.org>
 *
 * Permission to use, copy, modify, and distribute this software for any
 * purpose with or without fee is hereby granted, provided that the above
 * copyright notice and this permission notice appear in all copies.
 *
 * THE SOFTWARE IS PROVIDED "AS IS" AND THE AUTHOR DISCLAIMS ALL WARRANTIES
 * WITH REGARD TO THIS SOFTWARE INCLUDING ALL IMPLIED WARRANTIES OF
 * MERCHANTABILITY AND FITNESS. IN NO EVENT SHALL THE AUTHOR BE LIABLE FOR
 * ANY SPECIAL, DIRECT, INDIRECT, OR CONSEQUENTIAL DAMAGES OR ANY DAMAGES
 * WHATSOEVER RESULTING FROM LOSS OF USE, DATA OR PROFITS, WHETHER IN AN
 * ACTION OF CONTRACT, NEGLIGENCE OR OTHER TORTIOUS ACTION, ARISING OUT OF
 * OR IN CONNECTION WITH THE USE OR PERFORMANCE OF THIS SOFTWARE.
 */

/*
 * General Purpose Input/Output framework: /dev/gpio0 over the QCM2290 TLMM.
 * The ioctl handler is OpenBSD's gpio.c; unoq differences: one controller
 * (qctlmm) registered directly instead of through autoconf, no
 * GPIOATTACH/GPIODETACH (no gpio child drivers), plus GPIOPINBATCH, a
 * unoq extension that runs a list of pin operations in one call (bit-banged
 * protocols such as SWD would otherwise pay a syscall per edge).
 */

#include <sys/param.h>
#include <sys/systm.h>
#include <sys/conf.h>
#include <sys/fcntl.h>
#include <sys/ioctl.h>
#include <sys/gpio.h>
#include <sys/malloc.h>
#include <sys/queue.h>
#include <sys/vnode.h>
#include <sys/rwlock.h>

#include <dev/gpio/gpiovar.h>

extern int securelevel;

struct gpio_softc {
	gpio_chipset_tag_t		 sc_gc;		/* GPIO controller */
	gpio_pin_t			*sc_pins;	/* pins array */
	int				 sc_npins;	/* number of pins */

	int sc_opened;					/* atomic */
	LIST_HEAD(, gpio_name) 	 	 sc_names;	/* named pins */
	/*
	 * One ioctl at a time: pin names, pin state/flags and the chip's
	 * registers, and a GPIOPINBATCH runs as one unit (the MCU flasher
	 * relies on that).  Sleeping: a batch copies in and out under it.
	 */
	struct rwlock			 sc_lock;
};

static struct gpio_softc *gpio_sc;

int	gpio_pinbyname(struct gpio_softc *, char *gp_name);
int	gpio_ioctl(struct gpio_softc *, u_long, caddr_t, int);

/* Called by the pin controller driver once its pins can be used. */
void
gpio_register(gpio_chipset_tag_t gc, gpio_pin_t *pins, int npins)
{
	struct gpio_softc *sc;

	sc = malloc(sizeof(*sc), M_DEVBUF, M_WAITOK | M_ZERO);
	sc->sc_gc = gc;
	sc->sc_pins = pins;
	sc->sc_npins = npins;
	LIST_INIT(&sc->sc_names);
	rw_init(&sc->sc_lock, "gpio");
	__atomic_store_n(&gpio_sc, sc, __ATOMIC_RELEASE);
	printf("gpio0: %d pins\n", npins);
}

static int
gpioopen(dev_t dev, int flag, struct proc *p)
{
	struct gpio_softc *sc = gpio_sc;

	if (sc == NULL || minor(dev) != 0)
		return (ENXIO);
	/* unoq: several openers are fine (a flasher and gpioctl); the
	 * OpenBSD exclusive open only guarded GPIOATTACH */
	__atomic_add_fetch(&sc->sc_opened, 1, __ATOMIC_RELAXED);
	return (0);
}

static int
gpioclose(dev_t dev, int flag, struct proc *p)
{
	struct gpio_softc *sc = gpio_sc;

	if (sc == NULL)
		return (ENXIO);
	__atomic_sub_fetch(&sc->sc_opened, 1, __ATOMIC_RELAXED);
	return (0);
}

int
gpio_pinbyname(struct gpio_softc *sc, char *gp_name)
{
	struct gpio_name *nm;

	LIST_FOREACH(nm, &sc->sc_names, gp_next)
		if (!strcmp(nm->gp_name, gp_name))
			return (nm->gp_pin);
	return (-1);
}

/* unoq GPIOPINBATCH: run ops in order; reads store their value back */
static int
gpio_batch(struct gpio_softc *sc, struct gpio_pin_batch *b, int flag)
{
	gpio_chipset_tag_t gc = sc->sc_gc;
	struct gpio_batch_op *ops;
	size_t sz;
	int error;

	if ((flag & FWRITE) == 0)
		return (EBADF);
	if (b->gb_count == 0 || b->gb_count > GPIO_BATCH_MAX)
		return (EINVAL);
	sz = b->gb_count * sizeof(*ops);
	ops = malloc(sz, M_TEMP, M_WAITOK);
	if ((error = copyin(b->gb_ops, ops, sz)) != 0)
		goto out;
	for (u_int i = 0; i < b->gb_count; i++) {
		struct gpio_batch_op *o = &ops[i];
		int pin = o->go_pin;

		if (o->go_op == GPIO_BATCH_DELAY) {
			delay(o->go_value);
			continue;
		}
		if (pin < 0 || pin >= sc->sc_npins ||
		    sc->sc_pins[pin].pin_mapped) {
			error = EINVAL;
			goto out;
		}
		if (!(sc->sc_pins[pin].pin_flags & GPIO_PIN_SET) &&
		    securelevel > 0) {
			error = EPERM;
			goto out;
		}
		switch (o->go_op) {
		case GPIO_BATCH_READ:
			o->go_value = gpiobus_pin_read(gc, pin);
			break;
		case GPIO_BATCH_WRITE:
			gpiobus_pin_write(gc, pin, o->go_value ? 1 : 0);
			sc->sc_pins[pin].pin_state = o->go_value ? 1 : 0;
			break;
		case GPIO_BATCH_CTL:
			if ((o->go_value & sc->sc_pins[pin].pin_caps) !=
			    o->go_value) {
				error = ENODEV;
				goto out;
			}
			gpiobus_pin_ctl(gc, pin, o->go_value);
			sc->sc_pins[pin].pin_flags = o->go_value |
			    (sc->sc_pins[pin].pin_flags & GPIO_PIN_SET);
			break;
		default:
			error = EINVAL;
			goto out;
		}
	}
	error = copyout(ops, b->gb_ops, sz);
out:
	free(ops, M_TEMP, sz);
	return (error);
}

int
gpio_ioctl(struct gpio_softc *sc, u_long cmd, caddr_t data, int flag)
{
	gpio_chipset_tag_t gc;
	struct gpio_info *info;
	struct gpio_pin_op *op;
	struct gpio_name *nm;
	struct gpio_pin_set *set;
	int pin, value, flags, npins, found;

	gc = sc->sc_gc;

	switch (cmd) {
	case GPIOINFO:
		info = (struct gpio_info *)data;
		if (securelevel < 1)
			info->gpio_npins = sc->sc_npins;
		else {
			for (pin = npins = 0; pin < sc->sc_npins; pin++)
				if (sc->sc_pins[pin].pin_flags & GPIO_PIN_SET)
					++npins;
			info->gpio_npins = npins;
		}
		break;
	case GPIOPINREAD:
		op = (struct gpio_pin_op *)data;

		if (op->gp_name[0] != '\0') {
			pin = gpio_pinbyname(sc, op->gp_name);
			if (pin == -1)
				return (EINVAL);
		} else
			pin = op->gp_pin;

		if (pin < 0 || pin >= sc->sc_npins)
			return (EINVAL);

		if (!(sc->sc_pins[pin].pin_flags & GPIO_PIN_SET) &&
		    securelevel > 0)
			return (EPERM);

		/* return read value */
		op->gp_value = gpiobus_pin_read(gc, pin);
		break;
	case GPIOPINWRITE:
		if ((flag & FWRITE) == 0)
			return (EBADF);

		op = (struct gpio_pin_op *)data;

		if (op->gp_name[0] != '\0') {
			pin = gpio_pinbyname(sc, op->gp_name);
			if (pin == -1)
				return (EINVAL);
		} else
			pin = op->gp_pin;

		if (pin < 0 || pin >= sc->sc_npins)
			return (EINVAL);

		if (sc->sc_pins[pin].pin_mapped)
			return (EBUSY);

		if (!(sc->sc_pins[pin].pin_flags & GPIO_PIN_SET) &&
		    securelevel > 0)
			return (EPERM);

		value = op->gp_value;
		if (value != GPIO_PIN_LOW && value != GPIO_PIN_HIGH)
			return (EINVAL);

		gpiobus_pin_write(gc, pin, value);
		/* return old value */
		op->gp_value = sc->sc_pins[pin].pin_state;
		/* update current value */
		sc->sc_pins[pin].pin_state = value;
		break;
	case GPIOPINTOGGLE:
		if ((flag & FWRITE) == 0)
			return (EBADF);

		op = (struct gpio_pin_op *)data;

		if (op->gp_name[0] != '\0') {
			pin = gpio_pinbyname(sc, op->gp_name);
			if (pin == -1)
				return (EINVAL);
		} else
			pin = op->gp_pin;

		if (pin < 0 || pin >= sc->sc_npins)
			return (EINVAL);

		if (sc->sc_pins[pin].pin_mapped)
			return (EBUSY);

		if (!(sc->sc_pins[pin].pin_flags & GPIO_PIN_SET) &&
		    securelevel > 0)
			return (EPERM);

		value = (sc->sc_pins[pin].pin_state == GPIO_PIN_LOW ?
		    GPIO_PIN_HIGH : GPIO_PIN_LOW);
		gpiobus_pin_write(gc, pin, value);
		/* return old value */
		op->gp_value = sc->sc_pins[pin].pin_state;
		/* update current value */
		sc->sc_pins[pin].pin_state = value;
		break;
	case GPIOPINSET:
		if (securelevel > 0)
			return (EPERM);

		set = (struct gpio_pin_set *)data;

		if (set->gp_name[0] != '\0') {
			pin = gpio_pinbyname(sc, set->gp_name);
			if (pin == -1)
				return (EINVAL);
		} else
			pin = set->gp_pin;
		if (pin < 0 || pin >= sc->sc_npins)
			return (EINVAL);
		flags = set->gp_flags;
		/* check that the controller supports all requested flags */
		if ((flags & sc->sc_pins[pin].pin_caps) != flags)
			return (ENODEV);
		flags = set->gp_flags | GPIO_PIN_SET;

		set->gp_caps = sc->sc_pins[pin].pin_caps;
		/* return old value */
		set->gp_flags = sc->sc_pins[pin].pin_flags;
		if (flags > 0) {
			gpiobus_pin_ctl(gc, pin, flags);
			/* update current value */
			sc->sc_pins[pin].pin_flags = flags;
		}

		/* rename pin or new pin? */
		if (set->gp_name2[0] != '\0') {
			found = 0;
			LIST_FOREACH(nm, &sc->sc_names, gp_next)
				if (nm->gp_pin == pin) {
					strlcpy(nm->gp_name, set->gp_name2,
					    sizeof(nm->gp_name));
					found = 1;
					break;
				}
			if (!found) {
				nm = malloc(sizeof(*nm), M_DEVBUF, M_WAITOK);
				strlcpy(nm->gp_name, set->gp_name2,
				    sizeof(nm->gp_name));
				nm->gp_pin = pin;	/* resolved, not gp_pin */
				LIST_INSERT_HEAD(&sc->sc_names, nm, gp_next);
			}
		}
		break;
	case GPIOPINUNSET:
		if (securelevel > 0)
			return (EPERM);

		set = (struct gpio_pin_set *)data;
		if (set->gp_name[0] != '\0') {
			pin = gpio_pinbyname(sc, set->gp_name);
			if (pin == -1)
				return (EINVAL);
		} else
			pin = set->gp_pin;

		if (pin < 0 || pin >= sc->sc_npins)
			return (EINVAL);
		if (sc->sc_pins[pin].pin_mapped)
			return (EBUSY);
		if (!(sc->sc_pins[pin].pin_flags & GPIO_PIN_SET))
			return (EINVAL);

		LIST_FOREACH(nm, &sc->sc_names, gp_next) {
			if (nm->gp_pin == pin) {
				LIST_REMOVE(nm, gp_next);
				free(nm, M_DEVBUF, sizeof(*nm));
				break;
			}
		}
		sc->sc_pins[pin].pin_flags &= ~GPIO_PIN_SET;
		break;
	case GPIOPINBATCH:
		return (gpio_batch(sc, (struct gpio_pin_batch *)data, flag));
	default:
		return (ENOTTY);
	}

	return (0);
}

static int
gpioioctl(dev_t dev, u_long cmd, void *data, int flag, struct proc *p)
{
	struct gpio_softc *sc = __atomic_load_n(&gpio_sc, __ATOMIC_ACQUIRE);
	int error;

	if (sc == NULL)
		return (ENXIO);
	rw_enter_write(&sc->sc_lock);
	error = gpio_ioctl(sc, cmd, data, flag);
	rw_exit_write(&sc->sc_lock);
	return (error);
}

static const struct cdevsw gpio_cdevsw = {
	"gpio", gpioopen, gpioclose, NULL, NULL, gpioioctl, NULL, NULL, NULL
};

/* /dev/gpio0, once /dev exists */
void
gpio_mknodes(void)
{
	void make_node(const char *, enum vtype, mode_t, dev_t);

	if (gpio_sc == NULL)
		return;
	cdev_register(CDEV_GPIO, &gpio_cdevsw);
	make_node("/dev/gpio0", VCHR, 0600, makedev(CDEV_GPIO, 0));
}
