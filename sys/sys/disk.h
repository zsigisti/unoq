#ifndef _SYS_DISK_H_
#define _SYS_DISK_H_
#include <sys/param.h>
#include <sys/disklabel.h>
#include <sys/mutex.h>
#include <sys/rwlock.h>
#include <sys/time.h>

struct buf;
struct proc;

/*
 * A disk.  Drivers fill in name/unit/geometry and a strategy routine
 * that transfers bp->b_bcount bytes at absolute sector bp->b_rawblkno
 * (512-byte units) and calls biodone(bp).
 *
 * The disk layer runs one request per disk at a time (dk_busy, guarded
 * by a mutex in subr_disk.c), so a strategy routine may sleep while it
 * waits for the device without a second request reaching the
 * controller.  A driver's dk_ioctl runs
 * the same way, so it may change what strategy reads without a lock.
 *
 * The label and its flags (dk_label, dk_native, dk_labelsec,
 * dk_canwrite) are read and replaced whole under dk_mtx, a spin mutex,
 * so the I/O path can check bounds anywhere; dk_lblock (sleeping) keeps
 * relabels (read, set, write) apart while they do their disk I/O.
 */
struct disk {
	char		 dk_name[8];	/* "vd", "sd" */
	int		 dk_unit;
	u_int		 dk_secsize;	/* must be 512 for now */
	uint64_t	 dk_nsecs;
	void		(*dk_strategy)(struct disk *, struct buf *);
	/* optional: up to MAXRUN bytes of adjacent buffers in one command */
	void		(*dk_strategyv)(struct disk *, struct buf **, int);
	/* optional: empty the device's volatile write cache */
	int		(*dk_flush)(struct disk *);
	/* optional: n sectors from sec whose contents nobody needs */
	int		(*dk_discard)(struct disk *, uint64_t sec, uint64_t n);
	/* optional: write with interrupts off, for a panic; n = 0: flush */
	int		(*dk_dump)(struct disk *, uint64_t sec, void *, int n);
	/*
	 * optional: requests that overlap.  qmode switches the device over
	 * and back, alone as strategy is; between the two only qio is called,
	 * by any number of threads.  It fails without completing anything.
	 */
	int		(*dk_qmode)(struct disk *, int on);
	int		(*dk_qio)(struct disk *, struct buf **, int);
	void		*dk_softc;
	struct disklabel dk_label;
	int		 dk_native;	/* label read from disk (not spoofed) */
	uint64_t	 dk_labelsec;	/* where a native label lives/goes */
	int		 dk_canwrite;	/* dk_labelsec is valid */
	int		 dk_readonly;	/* driver refuses writes */
	/* wave1-emmc: driver ioctls the disk layer does not handle */
	int		(*dk_ioctl)(struct disk *, u_long, void *, int,
			    struct proc *);
	int		 dk_busy;	/* a request is in the driver */
	int		 dk_bwanted;	/* someone sleeps on dk_busy */
	int		 dk_busyread;	/* ... and that request is a read */
	int		 dk_xwait;	/* waiting to have the device alone */
	int		 dk_qon;	/* overlapping requests are switched on */
	int		 dk_nq;		/* that many are under way */
	int		 dk_qwant;	/* reads that waited for reads */
	u_int		 dk_nwrite;	/* writes since the last flush */
	/* for hw.diskstats, atomic: transfers, bytes ([1]: writes) */
	uint64_t	 dk_xfers[2], dk_bytes[2];
	uint64_t	 dk_time;	/* cntvct ticks with a request */
	struct mutex	 dk_mtx;	/* label + its flags (see above) */
	struct rwlock	 dk_lblock;	/* one relabel at a time */
};

#define MAXDISKS	8

struct diskstats {			/* hw.diskstats, as OpenBSD's */
	char		 ds_name[16];
	int		 ds_busy;
	uint64_t	 ds_rxfer, ds_wxfer;
	uint64_t	 ds_seek;
	uint64_t	 ds_rbytes, ds_wbytes;
	struct timeval	 ds_attachtime;
	struct timeval	 ds_timestamp;
	struct timeval	 ds_time;
};

int	disk_attach(struct disk *);
int	disk_isreadonly(dev_t);
struct disk *disk_lookup(dev_t, int *part);
int	disk_count(void);
int	disk_names(char *, size_t);
int	disk_stats(struct diskstats *, int);
void	disk_mknodes(void);
int	disk_io_can_sleep(void);
#endif
