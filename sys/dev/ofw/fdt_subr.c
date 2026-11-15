/* Helpers on top of OpenBSD's fdt.c: whole-tree searches by compatible. */
#include <sys/systm.h>
#include <dev/ofw/fdt.h>
#include <dev/ofw/openfirm.h>

extern struct fdt tree;		/* fdt.c */

void *
fdt_node(int handle)
{
	return (char *)tree.header + handle;
}

static int
walk(int node, const char *compat, int (*cb)(int, void *), void *arg)
{
	for (int n = node; n; n = OF_peer(n)) {
		if (compat == NULL || OF_is_compatible(n, compat)) {
			int r = cb(n, arg);
			if (r)
				return r;
		}
		int c = OF_child(n);
		if (c) {
			int r = walk(c, compat, cb, arg);
			if (r)
				return r;
		}
	}
	return 0;
}

int
fdt_foreach(const char *compat, int (*cb)(int, void *), void *arg)
{
	int root = OF_peer(0);
	if (root == 0)
		return 0;
	return walk(root, compat, cb, arg);
}

static int
first_cb(int node, void *arg)
{
	if (!OF_is_enabled(node))
		return 0;
	*(int *)arg = node;
	return 1;
}

/* First enabled node with the compatible string, or 0. */
int
fdt_find_compatible(const char *compat)
{
	int node = 0;
	fdt_foreach(compat, first_cb, &node);
	return node;
}
