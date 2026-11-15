/*
 * Autoconfiguration-lite: every driver registered with DRIVER() is
 * matched against enabled device-tree nodes by compatible string and
 * attached in cd_order.
 */
#include <sys/systm.h>
#include <sys/malloc.h>
#include <sys/device.h>
#include <dev/ofw/fdt.h>
#include <dev/ofw/openfirm.h>

extern const struct cfdriver *__start_set_drivers[], *__stop_set_drivers[];

struct match {
	const struct cfdriver *cd;
	int found;
};

static int
attach_cb(int node, void *arg)
{
	struct match *m = arg;
	const struct cfdriver *cd = m->cd;
	struct fdt_attach_args fa = { node };
	struct device *dv;

	if (!OF_is_enabled(node) && !(cd->cd_flags & CD_ANYSTATUS))
		return 0;
	for (const char * const *c = cd->cd_compat; *c; c++) {
		if (!OF_is_compatible(node, *c))
			continue;
		dv = malloc(MAX(cd->cd_softc_size, sizeof(*dv)), M_DEVBUF,
		    M_WAITOK | M_ZERO);
		snprintf(dv->dv_xname, sizeof(dv->dv_xname), "%s%d",
		    cd->cd_name, m->found);
		dv->dv_unit = m->found++;
		if (!(cd->cd_flags & CD_QUIET))
			printf("%s at fdt: ", dv->dv_xname);
		if (cd->cd_attach(dv, &fa) != 0) {
			free(dv, M_DEVBUF, 0);
			m->found--;
		}
		break;
	}
	return 0;
}

static void
autoconf_pass(int deferred)
{
	int maxorder = 0;

	for (const struct cfdriver **p = __start_set_drivers;
	    p < __stop_set_drivers; p++)
		if ((*p)->cd_order > maxorder)
			maxorder = (*p)->cd_order;
	for (int o = 0; o <= maxorder; o++)
		for (const struct cfdriver **p = __start_set_drivers;
		    p < __stop_set_drivers; p++) {
			if ((*p)->cd_order != o ||
			    !((*p)->cd_flags & CD_DEFER) != !deferred)
				continue;
			struct match m = { *p, 0 };
			fdt_foreach(NULL, attach_cb, &m);
		}
}

void
autoconf(void)
{
	autoconf_pass(0);
}

/* Drivers that could wedge the machine attach once it can recover. */
void
autoconf_deferred(void)
{
	autoconf_pass(1);
}

int
fdt_attach_node(struct fdt_attach_args *fa)
{
	return fa->fa_node;
}
