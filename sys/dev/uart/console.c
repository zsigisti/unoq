/* Console selection from /chosen/stdout-path. */
#include <sys/systm.h>
#include <dev/ofw/fdt.h>
#include <dev/ofw/openfirm.h>
#include <dev/uart/uart.h>

static int	cons_node;
static enum { CONS_NONE, CONS_PL011, CONS_GENI } cons_kind;

void
console_init(void)
{
	char path[128], *p;
	int chosen = OF_finddevice("/chosen"), node = -1;

	if (chosen != -1 &&
	    OF_getprop(chosen, "stdout-path", path, sizeof(path)) > 0) {
		path[sizeof(path) - 1] = 0;
		if ((p = strchr(path, ':')) != NULL)
			*p = 0;
		if (path[0] == '/') {
			node = OF_finddevice(path);
		} else {
			/* alias, e.g. "serial0" */
			int aliases = OF_finddevice("/aliases");
			char full[128];
			if (aliases != -1 && OF_getprop(aliases, path, full,
			    sizeof(full)) > 0) {
				full[sizeof(full) - 1] = 0;
				node = OF_finddevice(full);
			}
		}
	}
	if (node == -1)
		return;
	if (OF_is_compatible(node, "arm,pl011") && pl011_cnattach(node) == 0) {
		cons_kind = CONS_PL011;
		cons_node = node;
	} else if ((OF_is_compatible(node, "qcom,geni-debug-uart") ||
	    OF_is_compatible(node, "qcom,geni-uart")) &&
	    qcgeni_cnattach(node) == 0) {
		cons_kind = CONS_GENI;
		cons_node = node;
	}
}

void
console_intr_init(void)
{
	if (cons_kind == CONS_PL011)
		pl011_intr_attach(cons_node);
	else if (cons_kind == CONS_GENI)
		qcgeni_intr_attach(cons_node);
}
