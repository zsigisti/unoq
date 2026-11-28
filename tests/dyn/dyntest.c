/*
 * dyntest: a dynamically linked program (ld.so + libc.so).  Checks that
 * it really is dynamic, that libc works through the PLT, and dlopen/dlsym.
 */
#include <dlfcn.h>
#include <link.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int npass, nfail;
#define CHECK(name, cond) do { if (cond) { npass++; printf("PASS %s\n", name); } \
	else { nfail++; printf("FAIL %s\n", name); } } while (0)

static int
count_objs(struct dl_phdr_info *info, size_t size, void *arg)
{
	(*(int *)arg)++;
	if (info->dlpi_name && strstr(info->dlpi_name, "libc.so"))
		printf("  libc mapped from %s at %#lx\n", info->dlpi_name,
		    (unsigned long)info->dlpi_addr);
	return 0;
}

int
main(int argc, char **argv)
{
	int n = 0;
	char buf[64];

	setvbuf(stdout, NULL, _IOLBF, 0);
	dl_iterate_phdr(count_objs, &n);
	CHECK("dynamic: libc and ld.so are separate objects", n >= 3);
	snprintf(buf, sizeof(buf), "%d-%s", 42, "ok");
	CHECK("libc through the PLT", strcmp(buf, "42-ok") == 0);
	void *h = dlopen("libc.so.104.0", RTLD_NOW);
	CHECK("dlopen libc", h != NULL);
	size_t (*sl)(const char *) = h ? dlsym(h, "strlen") : NULL;
	CHECK("dlsym strlen", sl != NULL && sl("unoq") == 4);
	void *bad = dlopen("libnope.so.1.0", RTLD_NOW);
	CHECK("dlopen missing fails", bad == NULL && dlerror() != NULL);
	char *e = getenv("HOME");
	CHECK("environment", e != NULL);
	printf("dyntest: %d passed, %d failed\n", npass, nfail);
	return nfail != 0;
}
