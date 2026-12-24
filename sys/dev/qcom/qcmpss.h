/* Between the modem's driver parts.  MIT license, see LICENSE. */
#ifndef _DEV_QCMPSS_H_
#define _DEV_QCMPSS_H_
struct uio;

/* qcmpss.c */
volatile void *mpss_smem_get(int item, uint32_t *size);
volatile void *mpss_smem_alloc(int item, uint32_t size);
void	mpss_doorbell(int bit);

/* qcglink.c */
int	glink_prepare(void);
void	glink_start(void);
void	glink_stop(void);
int	qrtr_open(void);
void	qrtr_close(void);
int	qrtr_read(struct uio *, int ioflag);
int	qrtr_write(struct uio *);
int	qrtr_poll(int events);
int	rmtfs_open(void);
int	rmtfs_rw(struct uio *);
#endif
