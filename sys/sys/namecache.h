#ifndef _SYS_NAMECACHE_H_
#define _SYS_NAMECACHE_H_
/* name -> inode cache for directory lookups (sys/kern/vfs_cache.c) */

#define NC_NAMELEN	31		/* longer names are not cached */

struct ncstats {
	uint64_t	ncs_goodhits;	/* found, positive */
	uint64_t	ncs_neghits;	/* found, "not there" */
	uint64_t	ncs_miss;
	uint64_t	ncs_long;	/* name too long to cache */
};
extern struct ncstats ncstats;

int	nc_lookup(const void *mp, uint64_t dir, uint32_t gen,
	    const char *name, size_t len, uint64_t *ino);
void	nc_enter(const void *mp, uint64_t dir, uint32_t gen,
	    const char *name, size_t len, uint64_t ino);
void	nc_remove(const void *mp, uint64_t dir, uint32_t gen,
	    const char *name, size_t len);
void	nc_purge(const void *mp, uint64_t dir);
#endif
