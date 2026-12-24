#ifndef _SYS_NAMECACHE_H_
#define _SYS_NAMECACHE_H_
/* name -> inode cache for directory lookups (sys/kern/vfs_cache.c) */

#define NC_NAMELEN	31		/* longer names are not cached */

int	nc_lookup(const void *mp, uint64_t dir, uint32_t gen,
	    const char *name, size_t len, uint64_t *ino);
void	nc_enter(const void *mp, uint64_t dir, uint32_t gen,
	    const char *name, size_t len, uint64_t ino);
void	nc_remove(const void *mp, uint64_t dir, uint32_t gen,
	    const char *name, size_t len);
void	nc_purge(const void *mp);
#endif
