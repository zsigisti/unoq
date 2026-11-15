#ifndef _SYS_DEVICE_H_
#define _SYS_DEVICE_H_
/* Autoconf-lite: drivers attach to FDT nodes by compatible string. */
struct device {
	char		dv_xname[16];
	struct device	*dv_parent;
	int		dv_unit;
};

struct fdt_attach_args {
	int	fa_node;
};
struct cfdriver {
	const char	*cd_name;
	const char * const *cd_compat;	/* NULL-terminated */
	size_t		cd_softc_size;
	int		(*cd_attach)(struct device *, struct fdt_attach_args *);
	int		cd_ndevs;
	int		cd_order;	/* lower attaches first */
	int		cd_flags;
#define CD_ANYSTATUS	0x1	/* attach even if status = "disabled" */
#define CD_DEFER	0x2	/* attach late, from main(), interrupts on */
#define CD_QUIET	0x4	/* driver prints its own line (probes many nodes) */
};

#define DRIVER(sym) \
	static const struct cfdriver *__drv_##sym \
	__attribute__((used, section("set_drivers"))) = &sym
void	autoconf(void);
void	autoconf_deferred(void);
#endif
